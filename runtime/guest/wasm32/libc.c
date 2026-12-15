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
#include "include/netinet/in.h"
#include "include/arpa/inet.h"
#include "include/arpa/nameser.h"
#include "include/resolv.h"
#include "include/netdb.h"
#include "include/fnmatch.h"
#include "include/pwd.h"
#include "include/grp.h"
#include "include/iconv.h"
#include "include/sys/select.h"
#include "include/sys/uio.h"
#include "include/net/if.h"
#include "include/ifaddrs.h"
#include "include/sys/statvfs.h"
#include "include/sys/vfs.h"
#include "include/sched.h"
#include "include/mntent.h"
#include "include/dlfcn.h"
#include "include/err.h"
#include "include/sys/syscall.h"
#include "include/sys/inotify.h"
#include "include/sys/timerfd.h"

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
    NR_INOTIFY_INIT1 = 26,
    NR_INOTIFY_ADD_WATCH = 27,
    NR_INOTIFY_RM_WATCH = 28,
    NR_IOCTL = 29,
    NR_MKDIRAT = 34,
    NR_UNLINKAT = 35,
    NR_RENAMEAT = 38,
    NR_FTRUNCATE = 46,
    NR_FACCESSAT = 48,
    NR_CHDIR = 49,
    NR_SYMLINKAT = 36,
    NR_LINKAT = 37,
    NR_FCHMOD = 52,
    NR_FCHMODAT = 53,
    NR_FCHOWNAT = 54,
    NR_FCHOWN = 55,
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
    NR_READLINKAT = 78,
    NR_NEWFSTATAT = 79,
    NR_FSTAT = 80,
    NR_SYNC = 81,
    NR_FSYNC = 82,
    NR_FDATASYNC = 83,
    NR_TIMERFD_CREATE = 85,
    NR_TIMERFD_SETTIME = 86,
    NR_TIMERFD_GETTIME = 87,
    NR_EXIT = 93,
    NR_EXIT_GROUP = 94,
    NR_FUTEX = 98,
    NR_NANOSLEEP = 101,
    NR_CLOCK_GETTIME = 113,
    NR_SCHED_YIELD = 124,
    NR_KILL = 129,
    NR_SETPRIORITY = 140,
    NR_GETPRIORITY = 141,
    NR_GETPGID = 155,
    NR_GETSID = 156,
    NR_SETSID = 157,
    NR_UNAME = 160,
    NR_UMASK = 166,
    NR_GETPID = 172,
    NR_GETPPID = 173,
    NR_GETUID = 174,
    NR_GETEUID = 175,
    NR_GETGID = 176,
    NR_GETEGID = 177,
    NR_GETTID = 178,
    NR_SOCKET = 198,
    NR_SOCKETPAIR = 199,
    NR_BIND = 200,
    NR_LISTEN = 201,
    NR_ACCEPT = 202,
    NR_CONNECT = 203,
    NR_GETSOCKNAME = 204,
    NR_GETPEERNAME = 205,
    NR_SENDTO = 206,
    NR_RECVFROM = 207,
    NR_SETSOCKOPT = 208,
    NR_GETSOCKOPT = 209,
    NR_SHUTDOWN = 210,
    NR_SENDMSG = 211,
    NR_RECVMSG = 212,
    NR_CLONE = 220,
    NR_EXECVE = 221,
    NR_WAIT4 = 260,
    NR_MEMFD_CREATE = 279,
    // VMIA native wasm32 dynamic linker private syscalls (handled by host wasm_dylink loader).
    NR_VMIA_DLOPEN  = 0x564d0001,
    NR_VMIA_DLSYM   = 0x564d0002,
    NR_VMIA_DLCLOSE = 0x564d0003,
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

// ---- Allocator (O(1) segregated free-list over WASM memory.grow) --------------------------------
#define VMIA_BLOCK_MAGIC 0x564d414cu
typedef struct Block {
    size_t size;
    uint32_t bin;
    uint32_t magic;
    struct Block *next_free;
} Block;

#define VMIA_NUM_BINS 28
static Block *g_free_bins[VMIA_NUM_BINS];
static uintptr_t g_brk = 0;
static uintptr_t g_brk_end = 0;

static uint32_t vmia_size_to_bin(size_t size, size_t *rounded_out) {
    size_t cap = 16;
    uint32_t bin = 0;
    while (cap < size && bin + 1 < VMIA_NUM_BINS) {
        cap <<= 1;
        ++bin;
    }
    if (cap < size) cap = (size + 15u) & ~(size_t)15u;
    *rounded_out = cap;
    return bin;
}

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
    size_t cap = 0;
    uint32_t bin = vmia_size_to_bin(size, &cap);
    if (bin + 1 < VMIA_NUM_BINS) {
        Block *b = g_free_bins[bin];
        if (b) {
            g_free_bins[bin] = b->next_free;
            b->next_free = NULL;
            b->magic = VMIA_BLOCK_MAGIC;
            return (void *)(b + 1);
        }
    }
    Block *b = (Block *)sbrk_wasm(sizeof(Block) + cap);
    if (!b) return NULL;
    b->size = cap;
    b->bin = bin;
    b->magic = VMIA_BLOCK_MAGIC;
    b->next_free = NULL;
    return (void *)(b + 1);
}

void *calloc(size_t nmemb, size_t size) {
    size_t total = nmemb * size;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

void free(void *ptr) {
    if (!ptr || (uintptr_t)ptr < sizeof(Block) + 65536u || ((uintptr_t)ptr & 15u) != 0) return;
    Block *b = ((Block *)ptr) - 1;
    if (b->magic != VMIA_BLOCK_MAGIC) return;
    b->magic = 0;
    if (b->bin + 1 < VMIA_NUM_BINS) {
        b->next_free = g_free_bins[b->bin];
        g_free_bins[b->bin] = b;
    }
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (!size) { free(ptr); return NULL; }
    Block *b = ((Block *)ptr) - 1;
    if (b->magic != VMIA_BLOCK_MAGIC) return malloc(size);
    if (b->size >= size) return ptr;
    void *n = malloc(size);
    if (!n) return NULL;
    memcpy(n, ptr, b->size);
    free(ptr);
    return n;
}

void *aligned_alloc(size_t alignment, size_t size) {
    if (alignment <= 16) return malloc(size);
    if ((alignment & (alignment - 1)) != 0) { errno = EINVAL; return NULL; }
    size_t extra = alignment + sizeof(Block);
    void *raw = sbrk_wasm(size + extra);
    if (!raw) return NULL;
    uintptr_t start = (uintptr_t)raw + sizeof(Block);
    uintptr_t p = (start + (alignment - 1)) & ~(uintptr_t)(alignment - 1);
    Block *b = ((Block *)p) - 1;
    b->size = size;
    b->bin = VMIA_NUM_BINS - 1;
    b->magic = VMIA_BLOCK_MAGIC;
    b->next_free = NULL;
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
static int vmia_norm_open_flags(int flags) {
    if ((flags & 0x1f000000) == 0) return flags;
    int out = 0;
    int acc = flags & 0x14000000;
    if (acc == 0x14000000) out |= O_RDWR;
    else if (acc == 0x10000000) out |= O_WRONLY;
    else out |= O_RDONLY;
    if (flags & 0x00001000) out |= O_CREAT;
    if (flags & 0x00002000) out |= O_DIRECTORY;
    if (flags & 0x00004000) out |= O_EXCL;
    if (flags & 0x00008000) out |= O_TRUNC;
    if (flags & 0x00000001) out |= O_APPEND;
    if (flags & 0x00000004) out |= O_NONBLOCK;
    if (flags & 0x01000000) out |= O_NOFOLLOW;
    return out;
}
int openat(int dirfd, const char *path, int flags, ...) {
    if (dirfd == -2) dirfd = AT_FDCWD;
    flags = vmia_norm_open_flags(flags);
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, unsigned); va_end(ap);
    }
    return (int)sys_ret(vmia_syscall(NR_OPENAT, dirfd, (int64_t)(uintptr_t)path, flags, mode, 0, 0));
}
int open(const char *path, int flags, ...) {
    flags = vmia_norm_open_flags(flags);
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
int mprotect(void *addr, size_t len, int prot) {
    (void)addr; (void)len; (void)prot;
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
    struct { int64_t tv_sec; int64_t tv_nsec; } ts;
    void *tsp = NULL;
    if (timeout >= 0) {
        ts.tv_sec = timeout / 1000;
        ts.tv_nsec = (int64_t)(timeout % 1000) * 1000000LL;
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
int chmod(const char *path, mode_t mode) {
    return (int)sys_ret(vmia_syscall(NR_FCHMODAT, AT_FDCWD, (int64_t)(uintptr_t)path, mode, 0, 0, 0));
}
mode_t umask(mode_t mask) {
    return (mode_t)vmia_syscall(NR_UMASK, (int64_t)(mask & 0777), 0, 0, 0, 0, 0);
}
int inotify_init1(int flags) {
    return (int)sys_ret(vmia_syscall(NR_INOTIFY_INIT1, flags, 0, 0, 0, 0, 0));
}
int inotify_init(void) {
    return inotify_init1(0);
}
int inotify_add_watch(int fd, const char *pathname, uint32_t mask) {
    return (int)sys_ret(vmia_syscall(NR_INOTIFY_ADD_WATCH, fd, (int64_t)(uintptr_t)pathname, (int64_t)mask, 0, 0, 0));
}
int inotify_rm_watch(int fd, int wd) {
    return (int)sys_ret(vmia_syscall(NR_INOTIFY_RM_WATCH, fd, wd, 0, 0, 0, 0));
}
int timerfd_create(int clockid, int flags) {
    return (int)sys_ret(vmia_syscall(NR_TIMERFD_CREATE, clockid, flags, 0, 0, 0, 0));
}
int timerfd_settime(int fd, int flags, const struct itimerspec *new_value, struct itimerspec *old_value) {
    struct { int64_t isec, insec, vsec, vnsec; } kn = {0, 0, 0, 0}, ko = {0, 0, 0, 0};
    if (new_value) {
        kn.isec = new_value->it_interval.tv_sec;
        kn.insec = new_value->it_interval.tv_nsec;
        kn.vsec = new_value->it_value.tv_sec;
        kn.vnsec = new_value->it_value.tv_nsec;
    }
    int r = (int)sys_ret(vmia_syscall(NR_TIMERFD_SETTIME, fd, flags,
                                      new_value ? (int64_t)(uintptr_t)&kn : 0,
                                      old_value ? (int64_t)(uintptr_t)&ko : 0, 0, 0));
    if (r == 0 && old_value) {
        old_value->it_interval.tv_sec = ko.isec;
        old_value->it_interval.tv_nsec = (long)ko.insec;
        old_value->it_value.tv_sec = ko.vsec;
        old_value->it_value.tv_nsec = (long)ko.vnsec;
    }
    return r;
}
int timerfd_gettime(int fd, struct itimerspec *curr_value) {
    struct { int64_t isec, insec, vsec, vnsec; } kc = {0, 0, 0, 0};
    int r = (int)sys_ret(vmia_syscall(NR_TIMERFD_GETTIME, fd,
                                      curr_value ? (int64_t)(uintptr_t)&kc : 0, 0, 0, 0, 0));
    if (r == 0 && curr_value) {
        curr_value->it_interval.tv_sec = kc.isec;
        curr_value->it_interval.tv_nsec = (long)kc.insec;
        curr_value->it_value.tv_sec = kc.vsec;
        curr_value->it_value.tv_nsec = (long)kc.vnsec;
    }
    return r;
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
    int alloc = 0;
    if (!buf) {
        if (size == 0) size = 4096;
        buf = (char *)malloc(size);
        if (!buf) { errno = ENOMEM; return NULL; }
        alloc = 1;
    }
    int64_t r = sys_ret(vmia_syscall(NR_GETCWD, (int64_t)(uintptr_t)buf, (int64_t)size, 0, 0, 0, 0));
    if (r < 0) {
        if (alloc) free(buf);
        return NULL;
    }
    return buf;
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
int clock_getres(clockid_t clk_id, struct timespec *res) {
    int64_t linux_clk = (int64_t)clk_id;
    if ((uintptr_t)clk_id == (uintptr_t)&_CLOCK_REALTIME) linux_clk = 0;
    else if ((uintptr_t)clk_id == (uintptr_t)&_CLOCK_MONOTONIC) linux_clk = 1;
    else if ((uintptr_t)clk_id == (uintptr_t)&_CLOCK_PROCESS_CPUTIME_ID) linux_clk = 2;
    else if ((uintptr_t)clk_id == (uintptr_t)&_CLOCK_THREAD_CPUTIME_ID) linux_clk = 3;
    return (int)sys_ret(vmia_syscall(114 /* NR_CLOCK_GETRES */, linux_clk, (int64_t)(uintptr_t)res, 0, 0, 0, 0));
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
unsigned int sleep(unsigned int seconds) {
    struct timespec req = { (time_t)seconds, 0 }, rem = { 0, 0 };
    if (nanosleep(&req, &rem) < 0) return (unsigned int)rem.tv_sec;
    return 0;
}
int usleep(unsigned int usec) {
    struct timespec req = { (time_t)(usec / 1000000u), (long)((usec % 1000000u) * 1000u) };
    return nanosleep(&req, NULL);
}
int pause(void) {
    struct timespec req = { 3600, 0 };
    nanosleep(&req, NULL);
    errno = EINTR;
    return -1;
}
int sched_yield(void) {
    return (int)sys_ret(vmia_syscall(NR_SCHED_YIELD, 0, 0, 0, 0, 0, 0));
}
long sysconf(int name) {
    if (name == 30) return 4096; // _SC_PAGESIZE
    if (name == 83 || name == 84) return 1; // _SC_NPROCESSORS_CONF / _SC_NPROCESSORS_ONLN
    return -1;
}

// ---- Standard POSIX pthread runtime (real M:1 cooperative threads over NR_CLONE + NR_FUTEX) ----
#define VMIA_MAX_THREADS 64
#define VMIA_THREAD_STACK_SZ (256 * 1024)
#define VMIA_THREAD_ASYNC_SZ (64 * 1024)

struct vmia_thread_slot {
    int used;
    int done;
    void *retval;
    void *stack_buf;
    void *async_buf;
    void *tls[128];
};

static struct vmia_thread_slot g_threads[VMIA_MAX_THREADS];
static unsigned int g_tls_next_key = 0;

static unsigned int vmia_cur_slot(void) {
    int64_t tid = vmia_syscall(NR_GETTID, 0, 0, 0, 0, 0, 0);
    if (tid > 0 && tid <= VMIA_MAX_THREADS) return (unsigned int)(tid - 1);
    return 0;
}

uintptr_t pthread_self(void) {
    int64_t tid = vmia_syscall(NR_GETTID, 0, 0, 0, 0, 0, 0);
    return tid > 0 ? (uintptr_t)tid : 1;
}
int pthread_equal(uintptr_t a, uintptr_t b) { return a == b; }
int pthread_mutexattr_init(void *a) { if (a) *(int *)a = 0; return 0; }
int pthread_mutexattr_destroy(void *a) { (void)a; return 0; }
int pthread_mutexattr_settype(void *a, int t) { if (a) *(int *)a = t; return 0; }
// pthread_mutex_t bit layout (32-bit int, ABI-compatible with PTHREAD_MUTEX_INITIALIZER = 0):
//   bit 30:    recursive flag (PTHREAD_MUTEX_RECURSIVE)
//   bits 16-23: owner tid (0 = unlocked, 1..64 = owner)
//   bits 0-15:  lock count
#define VMIA_MUTEX_REC_BIT   0x40000000u
#define VMIA_MUTEX_OWNER_SH  16
#define VMIA_MUTEX_OWNER_MSK 0x00ff0000u
#define VMIA_MUTEX_CNT_MSK   0x0000ffffu

int pthread_mutex_init(void *m, const void *a) {
    if (m) {
        int rec = (a && *(const int *)a == 1 /* PTHREAD_MUTEX_RECURSIVE */) ? 1 : 0;
        *(uint32_t *)m = rec ? VMIA_MUTEX_REC_BIT : 0u;
    }
    return 0;
}
int pthread_mutex_destroy(void *m) { (void)m; return 0; }
int pthread_mutex_lock(void *m) {
    if (!m) return EINVAL;
    volatile uint32_t *lock = (volatile uint32_t *)m;
    uint32_t me = (uint32_t)pthread_self() & 0xffu;
    for (;;) {
        uint32_t v = *lock;
        uint32_t owner = (v & VMIA_MUTEX_OWNER_MSK) >> VMIA_MUTEX_OWNER_SH;
        uint32_t cnt = v & VMIA_MUTEX_CNT_MSK;
        if (cnt == 0) {
            *lock = (v & VMIA_MUTEX_REC_BIT) | (me << VMIA_MUTEX_OWNER_SH) | 1u;
            return 0;
        }
        if (owner == me && (v & VMIA_MUTEX_REC_BIT)) {
            *lock = (v & ~VMIA_MUTEX_CNT_MSK) | ((cnt + 1u) & VMIA_MUTEX_CNT_MSK);
            return 0;
        }
        vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)m, 0 /* FUTEX_WAIT */, (int64_t)(int32_t)v, 0, 0, 0);
    }
}
int pthread_mutex_trylock(void *m) {
    if (!m) return EINVAL;
    volatile uint32_t *lock = (volatile uint32_t *)m;
    uint32_t me = (uint32_t)pthread_self() & 0xffu;
    uint32_t v = *lock;
    uint32_t owner = (v & VMIA_MUTEX_OWNER_MSK) >> VMIA_MUTEX_OWNER_SH;
    uint32_t cnt = v & VMIA_MUTEX_CNT_MSK;
    if (cnt == 0) {
        *lock = (v & VMIA_MUTEX_REC_BIT) | (me << VMIA_MUTEX_OWNER_SH) | 1u;
        return 0;
    }
    if (owner == me && (v & VMIA_MUTEX_REC_BIT)) {
        *lock = (v & ~VMIA_MUTEX_CNT_MSK) | ((cnt + 1u) & VMIA_MUTEX_CNT_MSK);
        return 0;
    }
    return EBUSY;
}
int pthread_mutex_unlock(void *m) {
    if (!m) return EINVAL;
    volatile uint32_t *lock = (volatile uint32_t *)m;
    uint32_t v = *lock;
    uint32_t cnt = v & VMIA_MUTEX_CNT_MSK;
    if (cnt > 1) {
        *lock = (v & ~VMIA_MUTEX_CNT_MSK) | ((cnt - 1u) & VMIA_MUTEX_CNT_MSK);
        return 0;
    }
    *lock = (v & VMIA_MUTEX_REC_BIT);
    vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)m, 1 /* FUTEX_WAKE */, 1, 0, 0, 0);
    return 0;
}
int pthread_cond_init(void *c, const void *a) { (void)a; if (c) *(int *)c = 0; return 0; }
int pthread_cond_destroy(void *c) { (void)c; return 0; }
int pthread_cond_signal(void *c) {
    if (!c) return EINVAL;
    volatile int *seq = (volatile int *)c;
    (*seq)++;
    vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)c, 1 /* FUTEX_WAKE */, 1, 0, 0, 0);
    return 0;
}
int pthread_cond_broadcast(void *c) {
    if (!c) return EINVAL;
    volatile int *seq = (volatile int *)c;
    (*seq)++;
    vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)c, 1 /* FUTEX_WAKE */, 0x7fffffff, 0, 0, 0);
    return 0;
}
int pthread_cond_wait(void *c, void *m) {
    if (!c || !m) return EINVAL;
    int v = *(volatile int *)c;
    pthread_mutex_unlock(m);
    vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)c, 0 /* FUTEX_WAIT */, v, 0, 0, 0);
    pthread_mutex_lock(m);
    return 0;
}
int pthread_cond_timedwait(void *c, void *m, const struct timespec *ts) {
    if (!c || !m) return EINVAL;
    int v = *(volatile int *)c;
    pthread_mutex_unlock(m);
    int64_t r = vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)c, 0 /* FUTEX_WAIT */, v, (int64_t)(uintptr_t)ts, 0, 0);
    pthread_mutex_lock(m);
    return r == -110 /* -ETIMEDOUT */ ? ETIMEDOUT : 0;
}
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
    for (int i = 0; i < VMIA_MAX_THREADS; ++i) g_threads[i].tls[*key] = NULL;
    return 0;
}
int pthread_key_delete(unsigned int key) {
    if (key < 128) {
        for (int i = 0; i < VMIA_MAX_THREADS; ++i) g_threads[i].tls[key] = NULL;
    }
    return 0;
}
void *pthread_getspecific(unsigned int key) {
    if (key >= 128) return NULL;
    return g_threads[vmia_cur_slot()].tls[key];
}
int pthread_setspecific(unsigned int key, const void *val) {
    if (key >= 128) return EINVAL;
    g_threads[vmia_cur_slot()].tls[key] = (void *)val;
    return 0;
}

__attribute__((export_name("__vmia_thread_entry")))
void __vmia_thread_entry(int slot_idx, void *(*fn)(void *), void *arg) {
    void *rv = fn ? fn(arg) : NULL;
    if (slot_idx > 0 && slot_idx < VMIA_MAX_THREADS) {
        g_threads[slot_idx].retval = rv;
        g_threads[slot_idx].done = 1;
        vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)&g_threads[slot_idx].done, 1 /* FUTEX_WAKE */, 0x7fffffff, 0, 0, 0);
    }
    vmia_syscall(NR_EXIT, 0, 0, 0, 0, 0, 0);
}

int pthread_create(uintptr_t *tid, const void *attr, void *(*fn)(void *), void *arg) {
    (void)attr;
    if (!fn) return EINVAL;
    g_threads[0].used = 1;
    int slot = -1;
    for (int i = 1; i < VMIA_MAX_THREADS; ++i) {
        if (!g_threads[i].used) { slot = i; break; }
    }
    if (slot < 0) return EAGAIN;
    void *stack_buf = malloc(VMIA_THREAD_STACK_SZ);
    void *async_buf = malloc(VMIA_THREAD_ASYNC_SZ);
    if (!stack_buf || !async_buf) {
        free(stack_buf);
        free(async_buf);
        return EAGAIN;
    }
    memset(async_buf, 0, 64);
    memset(&g_threads[slot], 0, sizeof(g_threads[slot]));
    g_threads[slot].used = 1;
    g_threads[slot].done = 0;
    g_threads[slot].stack_buf = stack_buf;
    g_threads[slot].async_buf = async_buf;
    uintptr_t stack_top = ((uintptr_t)stack_buf + VMIA_THREAD_STACK_SZ) & ~(uintptr_t)15;
    int64_t r = vmia_syscall(NR_CLONE, 0x00010100 /* CLONE_VM | CLONE_THREAD */,
                             (int64_t)stack_top, (int64_t)(uintptr_t)fn,
                             (int64_t)(uintptr_t)arg, (int64_t)(uintptr_t)async_buf,
                             (int64_t)slot);
    if (r < 0) {
        g_threads[slot].used = 0;
        free(stack_buf);
        free(async_buf);
        return EAGAIN;
    }
    if (tid) *tid = (uintptr_t)(slot + 1);
    return 0;
}
int pthread_join(uintptr_t tid, void **retval) {
    if (tid < 2 || tid > VMIA_MAX_THREADS) return EINVAL;
    int slot = (int)(tid - 1);
    if (!g_threads[slot].used) return ESRCH;
    while (!g_threads[slot].done) {
        vmia_syscall(NR_FUTEX, (int64_t)(uintptr_t)&g_threads[slot].done, 0 /* FUTEX_WAIT */, 0, 0, 0, 0);
    }
    if (retval) *retval = g_threads[slot].retval;
    free(g_threads[slot].stack_buf);
    free(g_threads[slot].async_buf);
    g_threads[slot].used = 0;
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
int utimes(const char *filename, const struct timeval times[2]) {
    (void)filename; (void)times;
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
typedef struct { void (*fn)(void *); void *arg; } vmia_atexit_entry_t;
static vmia_atexit_entry_t g_atexit_static[256];
static vmia_atexit_entry_t *g_atexit_fns = g_atexit_static;
static size_t g_atexit_cap = 256;
static size_t g_atexit_count = 0;
int __cxa_atexit(void (*func)(void *), void *arg, void *dso_handle) {
    (void)dso_handle;
    if (!func) return -1;
    if (g_atexit_count >= g_atexit_cap) {
        size_t new_cap = g_atexit_cap * 2;
        vmia_atexit_entry_t *next = (vmia_atexit_entry_t *)malloc(new_cap * sizeof(vmia_atexit_entry_t));
        if (!next) return -1;
        memcpy(next, g_atexit_fns, g_atexit_count * sizeof(vmia_atexit_entry_t));
        if (g_atexit_fns != g_atexit_static) free(g_atexit_fns);
        g_atexit_fns = next;
        g_atexit_cap = new_cap;
    }
    g_atexit_fns[g_atexit_count].fn = func;
    g_atexit_fns[g_atexit_count].arg = arg;
    ++g_atexit_count;
    return 0;
}
static void vmia_atexit_thunk(void *arg) {
    void (*fn)(void) = (void (*)(void))(uintptr_t)arg;
    if (fn) fn();
}
int atexit(void (*func)(void)) {
    return __cxa_atexit(vmia_atexit_thunk, (void *)(uintptr_t)func, NULL);
}
void exit(int status) {
    while (g_atexit_count > 0) {
        --g_atexit_count;
        if (g_atexit_fns[g_atexit_count].fn) {
            g_atexit_fns[g_atexit_count].fn(g_atexit_fns[g_atexit_count].arg);
        }
    }
    _exit(status);
}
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
void clearerr(FILE *fp) { if (fp) { fp->eof = 0; fp->err = 0; } }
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

FILE *fdopen(int fd, const char *mode) {
    (void)mode;
    if (fd < 0) { errno = EBADF; return NULL; }
    FILE *fp = (FILE *)malloc(sizeof(FILE));
    if (!fp) { errno = ENOMEM; return NULL; }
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
void perror(const char *s) {
    if (s && *s) { fputs(s, stderr); fputs(": ", stderr); }
    fputs(strerror(errno), stderr);
    fputc('\n', stderr);
}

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
int vprintf(const char *fmt, va_list ap) {
    return vfprintf(stdout, fmt, ap);
}

double strtod_l(const char *s, char **endptr, locale_t loc) {
    (void)loc;
    return strtod(s, endptr);
}

static uint32_t g_default_rand_state[2] = {1u, 0u};
static uint32_t *g_rand_state_ptr = g_default_rand_state;

void srandom(unsigned int seed) {
    g_rand_state_ptr[0] = seed ? (uint32_t)seed : 1u;
}
long random(void) {
    uint32_t x = g_rand_state_ptr[0];
    x = x * 1103515245u + 12345u;
    g_rand_state_ptr[0] = x;
    return (long)(x & 0x7fffffffu);
}
char *initstate(unsigned int seed, char *state, size_t n) {
    if (!state || n < 8) {
        errno = EINVAL;
        return NULL;
    }
    char *old = (char *)g_rand_state_ptr;
    g_rand_state_ptr = (uint32_t *)(void *)state;
    g_rand_state_ptr[0] = seed ? (uint32_t)seed : 1u;
    return old;
}
char *setstate(char *state) {
    if (!state) {
        errno = EINVAL;
        return NULL;
    }
    char *old = (char *)g_rand_state_ptr;
    g_rand_state_ptr = (uint32_t *)(void *)state;
    return old;
}

int mkstemp(char *tmpl) {
    return mkostemp(tmpl, 0);
}

int mkostemp(char *tmpl, int flags) {
    if (!tmpl) { errno = EINVAL; return -1; }
    size_t len = strlen(tmpl);
    if (len < 6 || strcmp(tmpl + len - 6, "XXXXXX") != 0) {
        errno = EINVAL;
        return -1;
    }
    static uint32_t seq = 1;
    static const char alnum[] = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz";
    for (int attempt = 0; attempt < 128; ++attempt) {
        uint32_t v = (seq++ * 2654435761u) ^ (uint32_t)getpid() ^ (uint32_t)attempt;
        for (int i = 0; i < 6; ++i) {
            tmpl[len - 6 + i] = alnum[v % 62];
            v /= 62;
        }
        int fd = open(tmpl, O_RDWR | O_CREAT | O_EXCL | (flags & (O_CLOEXEC | O_APPEND)), 0600);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return -1;
    }
    errno = EEXIST;
    return -1;
}

int posix_fallocate(int fd, off_t offset, off_t len) {
    if (offset < 0 || len < 0) return EINVAL;
    struct stat st;
    if (fstat(fd, &st) != 0) return errno;
    off_t end = offset + len;
    if (end > st.st_size) {
        if (ftruncate(fd, end) != 0) return errno;
    }
    return 0;
}

FILE *tmpfile(void) {
    char tmpl[] = "/tmp/vmia_tmp_XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return NULL;
    (void)unlink(tmpl);
    FILE *fp = fdopen(fd, "w+");
    if (!fp) close(fd);
    return fp;
}

int link(const char *oldpath, const char *newpath) {
    return (int)sys_ret(vmia_syscall(NR_LINKAT, AT_FDCWD, (int64_t)(uintptr_t)oldpath, AT_FDCWD, (int64_t)(uintptr_t)newpath, 0, 0));
}

int symlink(const char *target, const char *linkpath) {
    return (int)sys_ret(vmia_syscall(NR_SYMLINKAT, (int64_t)(uintptr_t)target, AT_FDCWD, (int64_t)(uintptr_t)linkpath, 0, 0, 0));
}

ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    return (ssize_t)sys_ret(vmia_syscall(NR_READLINKAT, AT_FDCWD, (int64_t)(uintptr_t)pathname, (int64_t)(uintptr_t)buf, (int64_t)bufsiz, 0, 0));
}

char *realpath(const char *path, char *resolved_path) {
    if (!path || path[0] == '\0') {
        errno = path ? ENOENT : EINVAL;
        return NULL;
    }
    struct stat st;
    if (stat(path, &st) != 0) return NULL;
    char tmp[4096];
    size_t pos = 0;
    if (path[0] != '/') {
        if (!getcwd(tmp, sizeof(tmp))) return NULL;
        pos = strlen(tmp);
        if (pos == 1 && tmp[0] == '/') pos = 0;
    }
    const char *p = path;
    while (*p) {
        while (*p == '/') ++p;
        if (!*p) break;
        const char *seg = p;
        while (*p && *p != '/') ++p;
        size_t slen = (size_t)(p - seg);
        if (slen == 1 && seg[0] == '.') continue;
        if (slen == 2 && seg[0] == '.' && seg[1] == '.') {
            while (pos > 0 && tmp[pos - 1] != '/') --pos;
            if (pos > 0) --pos;
            continue;
        }
        if (pos + 1 + slen >= sizeof(tmp)) { errno = ENAMETOOLONG; return NULL; }
        tmp[pos++] = '/';
        memcpy(tmp + pos, seg, slen);
        pos += slen;
    }
    if (pos == 0) tmp[pos++] = '/';
    tmp[pos] = '\0';
    if (!resolved_path) {
        resolved_path = (char *)malloc(pos + 1);
        if (!resolved_path) return NULL;
    }
    memcpy(resolved_path, tmp, pos + 1);
    return resolved_path;
}

void *bsearch(const void *key, const void *base, size_t nmemb, size_t size,
              int (*compar)(const void *, const void *)) {
    const unsigned char *b = (const unsigned char *)base;
    size_t lo = 0, hi = nmemb;
    while (lo < hi) {
        size_t mid = lo + (hi - lo) / 2;
        const void *elem = b + mid * size;
        int c = compar(key, elem);
        if (c == 0) return (void *)elem;
        if (c < 0) hi = mid;
        else lo = mid + 1;
    }
    return NULL;
}

const struct in6_addr in6addr_any = {{{0}}};
const struct in6_addr in6addr_loopback = {{{0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,1}}};
int h_errno = 0;

int inet_pton(int af, const char *src, void *dst) {
    if (!src || !dst) return 0;
    if (af == AF_INET) {
        unsigned char out[4];
        const char *p = src;
        for (int i = 0; i < 4; ++i) {
            if (!isdigit((unsigned char)*p)) return 0;
            unsigned v = 0;
            while (isdigit((unsigned char)*p)) {
                v = v * 10u + (unsigned)(*p - '0');
                if (v > 255u) return 0;
                ++p;
            }
            out[i] = (unsigned char)v;
            if (i < 3) {
                if (*p != '.') return 0;
                ++p;
            }
        }
        if (*p != '\0') return 0;
        memcpy(dst, out, 4);
        return 1;
    }
    if (af == AF_INET6) {
        unsigned char out[16];
        memset(out, 0, sizeof(out));
        int groups[8];
        int ng = 0;
        int dcolon = -1;
        const char *p = src;
        if (*p == ':') {
            if (p[1] != ':') return 0;
            dcolon = 0;
            p += 2;
        }
        while (*p != '\0') {
            if (ng >= 8) return 0;
            const char *start = p;
            unsigned val = 0;
            int digits = 0;
            while ((*p >= '0' && *p <= '9') || (*p >= 'a' && *p <= 'f') || (*p >= 'A' && *p <= 'F')) {
                unsigned d = (*p <= '9') ? (unsigned)(*p - '0')
                           : (*p <= 'F') ? (unsigned)(*p - 'A' + 10)
                                         : (unsigned)(*p - 'a' + 10);
                val = (val << 4) | d;
                ++digits;
                if (digits > 4) return 0;
                ++p;
            }
            if (*p == '.' && ng <= 6) {
                unsigned char v4[4];
                if (inet_pton(AF_INET, start, v4) != 1) return 0;
                groups[ng++] = (v4[0] << 8) | v4[1];
                groups[ng++] = (v4[2] << 8) | v4[3];
                p += strlen(p);
                break;
            }
            if (digits == 0) return 0;
            groups[ng++] = (int)val;
            if (*p == '\0') break;
            if (*p != ':') return 0;
            ++p;
            if (*p == ':') {
                if (dcolon >= 0) return 0;
                dcolon = ng;
                ++p;
            } else if (*p == '\0') {
                return 0;
            }
        }
        if (dcolon >= 0) {
            if (ng > 8) return 0;
            int fill = 8 - ng;
            for (int i = 0; i < dcolon; ++i) {
                out[i * 2] = (unsigned char)(groups[i] >> 8);
                out[i * 2 + 1] = (unsigned char)(groups[i] & 0xff);
            }
            for (int i = dcolon; i < ng; ++i) {
                int idx = i + fill;
                out[idx * 2] = (unsigned char)(groups[i] >> 8);
                out[idx * 2 + 1] = (unsigned char)(groups[i] & 0xff);
            }
        } else {
            if (ng != 8) return 0;
            for (int i = 0; i < 8; ++i) {
                out[i * 2] = (unsigned char)(groups[i] >> 8);
                out[i * 2 + 1] = (unsigned char)(groups[i] & 0xff);
            }
        }
        memcpy(dst, out, 16);
        return 1;
    }
    errno = EAFNOSUPPORT;
    return -1;
}

const char *inet_ntop(int af, const void *src, char *dst, socklen_t size) {
    if (!src || !dst) { errno = EINVAL; return NULL; }
    if (af == AF_INET) {
        const unsigned char *b = (const unsigned char *)src;
        int n = snprintf(dst, (size_t)size, "%u.%u.%u.%u", b[0], b[1], b[2], b[3]);
        if (n < 0 || (socklen_t)n >= size) { errno = ENOSPC; return NULL; }
        return dst;
    }
    if (af == AF_INET6) {
        const unsigned char *b = (const unsigned char *)src;
        uint16_t w[8];
        for (int i = 0; i < 8; ++i) w[i] = (uint16_t)((b[i * 2] << 8) | b[i * 2 + 1]);
        int n = snprintf(dst, (size_t)size, "%x:%x:%x:%x:%x:%x:%x:%x",
                         w[0], w[1], w[2], w[3], w[4], w[5], w[6], w[7]);
        if (n < 0 || (socklen_t)n >= size) { errno = ENOSPC; return NULL; }
        return dst;
    }
    errno = EAFNOSUPPORT;
    return NULL;
}

in_addr_t inet_addr(const char *cp) {
    struct in_addr a;
    if (inet_pton(AF_INET, cp, &a) == 1) return a.s_addr;
    return INADDR_NONE;
}

char *inet_ntoa(struct in_addr in) {
    static char buf[INET_ADDRSTRLEN];
    inet_ntop(AF_INET, &in, buf, sizeof(buf));
    return buf;
}

int res_init(void) { return 0; }
int res_ninit(res_state statp) { if (statp) memset(statp, 0, sizeof(*statp)); return 0; }
void res_nclose(res_state statp) { (void)statp; }
int res_query(const char *dname, int class_id, int type, unsigned char *answer, int anslen) {
    (void)dname; (void)class_id; (void)type; (void)answer; (void)anslen;
    h_errno = HOST_NOT_FOUND;
    return -1;
}
int res_search(const char *dname, int class_id, int type, unsigned char *answer, int anslen) {
    return res_query(dname, class_id, type, answer, anslen);
}
int res_nquery(res_state statp, const char *dname, int class_id, int type, unsigned char *answer, int anslen) {
    (void)statp;
    return res_query(dname, class_id, type, answer, anslen);
}

int dn_expand(const unsigned char *msg, const unsigned char *eomorig,
              const unsigned char *comp_dn, char *exp_dn, int length) {
    if (!msg || !eomorig || !comp_dn || !exp_dn || length <= 0) return -1;
    const unsigned char *p = comp_dn;
    char *dst = exp_dn;
    char *end = exp_dn + length - 1;
    int len_consumed = -1;
    int jumps = 0;
    while (p < eomorig) {
        unsigned char c = *p;
        if (c == 0) {
            if (len_consumed < 0) len_consumed = (int)(p - comp_dn + 1);
            break;
        }
        if ((c & 0xc0u) == 0xc0u) {
            if (p + 1 >= eomorig || ++jumps > 64) return -1;
            if (len_consumed < 0) len_consumed = (int)(p - comp_dn + 2);
            unsigned off = ((unsigned)(c & 0x3fu) << 8) | p[1];
            if (msg + off >= eomorig) return -1;
            p = msg + off;
            continue;
        }
        if (p + 1 + c > eomorig) return -1;
        if (dst != exp_dn) {
            if (dst >= end) return -1;
            *dst++ = '.';
        }
        if (dst + c > end) return -1;
        memcpy(dst, p + 1, c);
        dst += c;
        p += 1 + c;
    }
    *dst = '\0';
    return len_consumed < 0 ? -1 : len_consumed;
}

const char *gai_strerror(int errcode) {
    switch (errcode) {
        case EAI_NONAME: return "Name or service not known";
        case EAI_AGAIN:  return "Temporary failure in name resolution";
        case EAI_FAMILY: return "Address family not supported";
        case EAI_MEMORY: return "Memory allocation failure";
        default:         return "Unknown error";
    }
}

int getaddrinfo(const char *node, const char *service,
                const struct addrinfo *hints, struct addrinfo **res) {
    (void)hints;
    if (!res) return EAI_FAIL;
    *res = NULL;
    struct in_addr a;
    if (!node || strcmp(node, "localhost") == 0) {
        a.s_addr = htonl(INADDR_LOOPBACK);
    } else if (inet_pton(AF_INET, node, &a) != 1) {
        return EAI_NONAME;
    }
    unsigned port = 0;
    if (service && *service) port = (unsigned)atoi(service);
    struct addrinfo *ai = (struct addrinfo *)calloc(1, sizeof(*ai));
    struct sockaddr_in *sa = (struct sockaddr_in *)calloc(1, sizeof(*sa));
    if (!ai || !sa) { free(ai); free(sa); return EAI_MEMORY; }
    sa->sin_family = AF_INET;
    sa->sin_port = htons((uint16_t)port);
    sa->sin_addr = a;
    ai->ai_family = AF_INET;
    ai->ai_socktype = SOCK_STREAM;
    ai->ai_addrlen = sizeof(*sa);
    ai->ai_addr = (struct sockaddr *)sa;
    *res = ai;
    return 0;
}

void freeaddrinfo(struct addrinfo *res) {
    while (res) {
        struct addrinfo *next = res->ai_next;
        free(res->ai_addr);
        free(res->ai_canonname);
        free(res);
        res = next;
    }
}

int getnameinfo(const struct sockaddr *addr, socklen_t addrlen,
                char *host, socklen_t hostlen,
                char *serv, socklen_t servlen, int flags) {
    (void)flags;
    if (!addr || addrlen < (socklen_t)sizeof(struct sockaddr_in) || addr->sa_family != AF_INET)
        return EAI_FAMILY;
    const struct sockaddr_in *sa = (const struct sockaddr_in *)addr;
    if (host && hostlen > 0) {
        if (!inet_ntop(AF_INET, &sa->sin_addr, host, hostlen)) return EAI_FAIL;
    }
    if (serv && servlen > 0) {
        snprintf(serv, (size_t)servlen, "%u", (unsigned)ntohs(sa->sin_port));
    }
    return 0;
}

// ---- POSIX fnmatch, pwd, grp, iconv, select, signal, uio, string, stdio, pthread TLS -----------
static int fnmatch_impl(const char *p, const char *s, int flags) {
    int nocase = (flags & FNM_CASEFOLD) != 0;
    int path = (flags & FNM_PATHNAME) != 0;
    int noesc = (flags & FNM_NOESCAPE) != 0;
    while (*p) {
        char c = *p++;
        if (c == '?') {
            if (!*s || (path && *s == '/')) return FNM_NOMATCH;
            ++s;
        } else if (c == '*') {
            while (*p == '*') ++p;
            if (!*p) return (path && strchr(s, '/')) ? FNM_NOMATCH : 0;
            for (; *s; ++s) {
                if (fnmatch_impl(p, s, flags) == 0) return 0;
                if (path && *s == '/') break;
            }
            return fnmatch_impl(p, s, flags);
        } else if (c == '[') {
            if (!*s || (path && *s == '/')) return FNM_NOMATCH;
            int neg = (*p == '!' || *p == '^');
            if (neg) ++p;
            int matched = 0;
            unsigned char sc = (unsigned char)(nocase ? tolower((unsigned char)*s) : *s);
            while (*p && *p != ']') {
                unsigned char c1 = (unsigned char)(nocase ? tolower((unsigned char)*p) : *p);
                ++p;
                if (*p == '-' && p[1] && p[1] != ']') {
                    ++p;
                    unsigned char c2 = (unsigned char)(nocase ? tolower((unsigned char)*p) : *p);
                    ++p;
                    if (sc >= c1 && sc <= c2) matched = 1;
                } else if (sc == c1) {
                    matched = 1;
                }
            }
            if (*p == ']') ++p;
            if (matched == neg) return FNM_NOMATCH;
            ++s;
        } else {
            if (c == '\\' && !noesc && *p) c = *p++;
            unsigned char pc = (unsigned char)(nocase ? tolower((unsigned char)c) : c);
            unsigned char sc = (unsigned char)(nocase ? tolower((unsigned char)*s) : *s);
            if (!*s || pc != sc) return FNM_NOMATCH;
            ++s;
        }
    }
    return *s == '\0' ? 0 : FNM_NOMATCH;
}

int fnmatch(const char *pattern, const char *string, int flags) {
    if (!pattern || !string) return FNM_NOMATCH;
    return fnmatch_impl(pattern, string, flags);
}

static struct passwd g_root_pw = {
    "root", "x", 0, 0, "root", "/root", "/bin/sh"
};
struct passwd *getpwuid(uid_t uid) { return uid == 0 ? &g_root_pw : NULL; }
struct passwd *getpwnam(const char *name) { return (name && strcmp(name, "root") == 0) ? &g_root_pw : NULL; }
int getpwuid_r(uid_t uid, struct passwd *pwd, char *buf, size_t buflen, struct passwd **result) {
    (void)buf; (void)buflen;
    if (!pwd || !result) return EINVAL;
    if (uid != 0) { *result = NULL; return 0; }
    *pwd = g_root_pw;
    *result = pwd;
    return 0;
}
int getpwnam_r(const char *name, struct passwd *pwd, char *buf, size_t buflen, struct passwd **result) {
    (void)buf; (void)buflen;
    if (!pwd || !result) return EINVAL;
    if (!name || strcmp(name, "root") != 0) { *result = NULL; return 0; }
    *pwd = g_root_pw;
    *result = pwd;
    return 0;
}

static char *g_root_gr_mem[] = { "root", NULL };
static struct group g_root_gr = { "root", "x", 0, g_root_gr_mem };
struct group *getgrgid(gid_t gid) { return gid == 0 ? &g_root_gr : NULL; }
struct group *getgrnam(const char *name) { return (name && strcmp(name, "root") == 0) ? &g_root_gr : NULL; }
int getgrgid_r(gid_t gid, struct group *grp, char *buf, size_t buflen, struct group **result) {
    (void)buf; (void)buflen;
    if (!grp || !result) return EINVAL;
    if (gid != 0) { *result = NULL; return 0; }
    *grp = g_root_gr;
    *result = grp;
    return 0;
}
int getgrnam_r(const char *name, struct group *grp, char *buf, size_t buflen, struct group **result) {
    (void)buf; (void)buflen;
    if (!grp || !result) return EINVAL;
    if (!name || strcmp(name, "root") != 0) { *result = NULL; return 0; }
    *grp = g_root_gr;
    *result = grp;
    return 0;
}

// Pure-C iconv supporting UTF-8, ASCII, ISO-8859-1 / LATIN1
enum { VMIA_ENC_UTF8 = 1, VMIA_ENC_ASCII = 2, VMIA_ENC_LATIN1 = 3 };
static int vmia_parse_enc(const char *name) {
    if (!name) return 0;
    if (strcasecmp(name, "UTF-8") == 0 || strcasecmp(name, "UTF8") == 0 ||
        strncasecmp(name, "UTF-8//", 7) == 0 || strncasecmp(name, "UTF8//", 6) == 0)
        return VMIA_ENC_UTF8;
    if (strcasecmp(name, "ASCII") == 0 || strcasecmp(name, "US-ASCII") == 0 ||
        strcasecmp(name, "ANSI_X3.4-1968") == 0 || strcasecmp(name, "C") == 0 ||
        strcasecmp(name, "POSIX") == 0)
        return VMIA_ENC_ASCII;
    if (strcasecmp(name, "ISO-8859-1") == 0 || strcasecmp(name, "ISO8859-1") == 0 ||
        strcasecmp(name, "LATIN1") == 0)
        return VMIA_ENC_LATIN1;
    return 0;
}
iconv_t iconv_open(const char *tocode, const char *fromcode) {
    int to = vmia_parse_enc(tocode);
    int fr = vmia_parse_enc(fromcode);
    if (!to || !fr) { errno = EINVAL; return (iconv_t)-1; }
    return (iconv_t)(uintptr_t)((fr << 8) | to);
}
size_t iconv(iconv_t cd, char **inbuf, size_t *inbytesleft,
             char **outbuf, size_t *outbytesleft) {
    if (cd == (iconv_t)-1) { errno = EBADF; return (size_t)-1; }
    if (!inbuf || !*inbuf) return 0;
    int fr = (int)(((uintptr_t)cd >> 8) & 0xff);
    int to = (int)((uintptr_t)cd & 0xff);
    size_t n = 0;
    while (*inbytesleft > 0) {
        unsigned char c = (unsigned char)**inbuf;
        if (fr == to || (c < 0x80)) {
            if (*outbytesleft == 0) { errno = E2BIG; return (size_t)-1; }
            **outbuf = (char)c;
            (*inbuf)++; (*inbytesleft)--;
            (*outbuf)++; (*outbytesleft)--;
            continue;
        }
        if (fr == VMIA_ENC_LATIN1 && to == VMIA_ENC_UTF8) {
            if (*outbytesleft < 2) { errno = E2BIG; return (size_t)-1; }
            (*outbuf)[0] = (char)(0xc0 | (c >> 6));
            (*outbuf)[1] = (char)(0x80 | (c & 0x3f));
            (*inbuf)++; (*inbytesleft)--;
            (*outbuf) += 2; (*outbytesleft) -= 2;
            continue;
        }
        if (fr == VMIA_ENC_UTF8 && to == VMIA_ENC_LATIN1 && (c & 0xe0) == 0xc0 && *inbytesleft >= 2) {
            unsigned cp = ((unsigned)(c & 0x1f) << 6) | ((unsigned)(unsigned char)(*inbuf)[1] & 0x3f);
            if (cp <= 0xff) {
                if (*outbytesleft < 1) { errno = E2BIG; return (size_t)-1; }
                **outbuf = (char)cp;
                (*inbuf) += 2; (*inbytesleft) -= 2;
                (*outbuf)++; (*outbytesleft)--;
                continue;
            }
        }
        errno = EILSEQ;
        return (size_t)-1;
    }
    return n;
}
int iconv_close(iconv_t cd) {
    if (cd == (iconv_t)-1) { errno = EBADF; return -1; }
    return 0;
}

int select(int nfds, fd_set *readfds, fd_set *writefds, fd_set *exceptfds, struct timeval *timeout) {
    if (nfds < 0 || nfds > FD_SETSIZE) { errno = EINVAL; return -1; }
    struct pollfd pfds[64];
    nfds_t count = 0;
    for (int fd = 0; fd < nfds && count < 64; ++fd) {
        short ev = 0;
        if (readfds && FD_ISSET(fd, readfds)) ev |= POLLIN;
        if (writefds && FD_ISSET(fd, writefds)) ev |= POLLOUT;
        if (exceptfds && FD_ISSET(fd, exceptfds)) ev |= POLLPRI;
        if (ev) {
            pfds[count].fd = fd;
            pfds[count].events = ev;
            pfds[count].revents = 0;
            ++count;
        }
    }
    int ms = -1;
    if (timeout) {
        long long total = (long long)timeout->tv_sec * 1000LL + (long long)(timeout->tv_usec / 1000);
        ms = total > 0x7fffffffLL ? 0x7fffffff : (int)total;
    }
    int r = poll(pfds, count, ms);
    if (r < 0) return -1;
    if (readfds) FD_ZERO(readfds);
    if (writefds) FD_ZERO(writefds);
    if (exceptfds) FD_ZERO(exceptfds);
    int ready = 0;
    for (nfds_t i = 0; i < count; ++i) {
        if (readfds && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) { FD_SET(pfds[i].fd, readfds); ++ready; }
        if (writefds && (pfds[i].revents & (POLLOUT | POLLERR))) { FD_SET(pfds[i].fd, writefds); ++ready; }
        if (exceptfds && (pfds[i].revents & POLLPRI)) { FD_SET(pfds[i].fd, exceptfds); ++ready; }
    }
    return ready;
}

static sigset_t g_sigmask = 0;
int sigemptyset(sigset_t *set) { if (!set) { errno = EINVAL; return -1; } *set = 0; return 0; }
int sigfillset(sigset_t *set) { if (!set) { errno = EINVAL; return -1; } *set = ~0ULL; return 0; }
int sigaddset(sigset_t *set, int signum) {
    if (!set || signum <= 0 || signum >= NSIG) { errno = EINVAL; return -1; }
    *set |= (1ULL << (signum - 1));
    return 0;
}
int sigdelset(sigset_t *set, int signum) {
    if (!set || signum <= 0 || signum >= NSIG) { errno = EINVAL; return -1; }
    *set &= ~(1ULL << (signum - 1));
    return 0;
}
int sigismember(const sigset_t *set, int signum) {
    if (!set || signum <= 0 || signum >= NSIG) { errno = EINVAL; return -1; }
    return ((*set & (1ULL << (signum - 1))) != 0) ? 1 : 0;
}
int sigprocmask(int how, const sigset_t *set, sigset_t *oldset) {
    if (oldset) *oldset = g_sigmask;
    if (set) {
        if (how == SIG_BLOCK) g_sigmask |= *set;
        else if (how == SIG_UNBLOCK) g_sigmask &= ~(*set);
        else if (how == SIG_SETMASK) g_sigmask = *set;
        else { errno = EINVAL; return -1; }
    }
    return 0;
}
int pthread_sigmask(int how, const sigset_t *set, sigset_t *oldset) {
    return sigprocmask(how, set, oldset) == 0 ? 0 : errno;
}
static struct sigaction g_sigactions[NSIG];
int sigaction(int signum, const struct sigaction *act, struct sigaction *oldact) {
    if (signum <= 0 || signum >= NSIG) { errno = EINVAL; return -1; }
    if (oldact) *oldact = g_sigactions[signum];
    if (act) g_sigactions[signum] = *act;
    return 0;
}
int kill(pid_t pid, int sig) {
    return (int)sys_ret(vmia_syscall(NR_KILL, pid, sig, 0, 0, 0, 0));
}

int fstatat(int dirfd, const char *path, struct stat *st, int flags) {
    uint8_t kst[128];
    int64_t r = sys_ret(vmia_syscall(NR_NEWFSTATAT, dirfd, (int64_t)(uintptr_t)path, (int64_t)(uintptr_t)kst, flags, 0, 0));
    if (r < 0) return -1;
    if (st) {
        memset(st, 0, sizeof(*st));
        uint64_t v64; uint32_t v32; int64_t s64;
        memcpy(&v64, kst + 0, 8); st->st_dev = v64;
        memcpy(&v64, kst + 8, 8); st->st_ino = v64;
        memcpy(&v32, kst + 16, 4); st->st_mode = v32;
        memcpy(&v32, kst + 20, 4); st->st_nlink = v32;
        memcpy(&v32, kst + 24, 4); st->st_uid = v32;
        memcpy(&v32, kst + 28, 4); st->st_gid = v32;
        memcpy(&v64, kst + 32, 8); st->st_rdev = v64;
        memcpy(&s64, kst + 48, 8); st->st_size = s64;
        memcpy(&v32, kst + 56, 4); st->st_blksize = (blksize_t)v32;
        memcpy(&s64, kst + 64, 8); st->st_blocks = s64;
        memcpy(&s64, kst + 72, 8); st->st_atim.tv_sec = s64;
        memcpy(&s64, kst + 80, 8); st->st_atim.tv_nsec = (long)s64;
        memcpy(&s64, kst + 88, 8); st->st_mtim.tv_sec = s64;
        memcpy(&s64, kst + 96, 8); st->st_mtim.tv_nsec = (long)s64;
        memcpy(&s64, kst + 104, 8); st->st_ctim.tv_sec = s64;
        memcpy(&s64, kst + 112, 8); st->st_ctim.tv_nsec = (long)s64;
    }
    return 0;
}

pid_t getppid(void) { return (pid_t)sys_ret(vmia_syscall(NR_GETPPID, 0, 0, 0, 0, 0, 0)); }
uid_t getuid(void)  { return (uid_t)sys_ret(vmia_syscall(NR_GETUID, 0, 0, 0, 0, 0, 0)); }
uid_t geteuid(void) { return (uid_t)sys_ret(vmia_syscall(NR_GETEUID, 0, 0, 0, 0, 0, 0)); }
gid_t getgid(void)  { return (gid_t)sys_ret(vmia_syscall(NR_GETGID, 0, 0, 0, 0, 0, 0)); }
gid_t getegid(void) { return (gid_t)sys_ret(vmia_syscall(NR_GETEGID, 0, 0, 0, 0, 0, 0)); }
int isatty(int fd) {
    if (fd < 0) { errno = EBADF; return 0; }
    unsigned char termios_buf[64];
    int r = ioctl(fd, 0x5401UL /* TCGETS */, termios_buf);
    return r == 0 ? 1 : 0;
}
int execve(const char *path, char *const argv[], char *const envp[]) {
    return (int)sys_ret(vmia_syscall(NR_EXECVE, (int64_t)(uintptr_t)path, (int64_t)(uintptr_t)argv, (int64_t)(uintptr_t)envp, 0, 0, 0));
}
int execv(const char *path, char *const argv[]) { return execve(path, argv, __environ); }
int execvp(const char *file, char *const argv[]) { return execve(file, argv, __environ); }

ssize_t readv(int fd, const struct iovec *iov, int iovcnt) {
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; ++i) {
        if (iov[i].iov_len == 0) continue;
        ssize_t n = read(fd, iov[i].iov_base, iov[i].iov_len);
        if (n < 0) return total > 0 ? total : -1;
        total += n;
        if ((size_t)n < iov[i].iov_len) break;
    }
    return total;
}
ssize_t writev(int fd, const struct iovec *iov, int iovcnt) {
    ssize_t total = 0;
    for (int i = 0; i < iovcnt; ++i) {
        if (iov[i].iov_len == 0) continue;
        ssize_t n = write(fd, iov[i].iov_base, iov[i].iov_len);
        if (n < 0) return total > 0 ? total : -1;
        total += n;
        if ((size_t)n < iov[i].iov_len) break;
    }
    return total;
}

int getc_unlocked(FILE *fp) { return fgetc(fp); }
void flockfile(FILE *fp) { (void)fp; }
void funlockfile(FILE *fp) { (void)fp; }

ssize_t getdelim(char **lineptr, size_t *n, int delim, FILE *stream) {
    if (!lineptr || !n || !stream) { errno = EINVAL; return -1; }
    if (!*lineptr || *n == 0) {
        *n = 128;
        *lineptr = (char *)malloc(*n);
        if (!*lineptr) return -1;
    }
    size_t len = 0;
    for (;;) {
        int c = fgetc(stream);
        if (c == EOF) {
            if (len == 0) return -1;
            break;
        }
        if (len + 2 > *n) {
            size_t nn = (*n) * 2;
            char *p = (char *)realloc(*lineptr, nn);
            if (!p) return -1;
            *lineptr = p;
            *n = nn;
        }
        (*lineptr)[len++] = (char)c;
        if (c == delim) break;
    }
    (*lineptr)[len] = '\0';
    return (ssize_t)len;
}
ssize_t getline(char **lineptr, size_t *n, FILE *stream) {
    return getdelim(lineptr, n, '\n', stream);
}
void setbuf(FILE *fp, char *buf) {
    setvbuf(fp, buf, buf ? _IOFBF : _IONBF, BUFSIZ);
}
int setvbuf(FILE *fp, char *buf, int mode, size_t size) {
    (void)fp; (void)buf; (void)mode; (void)size;
    return 0;
}
__attribute__((weak))
int vasprintf(char **strp, const char *fmt, va_list ap) {
    if (!strp) return -1;
    va_list ap2;
    va_copy(ap2, ap);
    int len = vsnprintf(NULL, 0, fmt, ap2);
    va_end(ap2);
    if (len < 0) { *strp = NULL; return -1; }
    char *buf = (char *)malloc((size_t)len + 1);
    if (!buf) { *strp = NULL; return -1; }
    vsnprintf(buf, (size_t)len + 1, fmt, ap);
    *strp = buf;
    return len;
}
__attribute__((weak))
int asprintf(char **strp, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vasprintf(strp, fmt, ap);
    va_end(ap);
    return r;
}

int strerror_r(int errnum, char *buf, size_t buflen) {
    if (!buf || buflen == 0) return EINVAL;
    const char *s = strerror(errnum);
    size_t len = strlen(s);
    if (len >= buflen) {
        memcpy(buf, s, buflen - 1);
        buf[buflen - 1] = '\0';
        return ERANGE;
    }
    memcpy(buf, s, len + 1);
    return 0;
}
char *strsignal(int sig) {
    static char buf[32];
    snprintf(buf, sizeof(buf), "Signal %d", sig);
    return buf;
}
int strcoll(const char *s1, const char *s2) { return strcmp(s1, s2); }
size_t strxfrm(char *dst, const char *src, size_t n) {
    size_t len = strlen(src);
    if (dst && n > 0) {
        size_t cp = len < n ? len : n - 1;
        memcpy(dst, src, cp);
        dst[cp] = '\0';
    }
    return len;
}
size_t strlcpy(char *dst, const char *src, size_t size) {
    size_t len = strlen(src);
    if (size > 0) {
        size_t cp = len < size ? len : size - 1;
        memcpy(dst, src, cp);
        dst[cp] = '\0';
    }
    return len;
}
size_t strlcat(char *dst, const char *src, size_t size) {
    size_t dlen = strnlen(dst, size);
    size_t slen = strlen(src);
    if (dlen == size) return size + slen;
    size_t rem = size - dlen - 1;
    size_t cp = slen < rem ? slen : rem;
    memcpy(dst + dlen, src, cp);
    dst[dlen + cp] = '\0';
    return dlen + slen;
}
int strcasecmp(const char *s1, const char *s2) {
    while (*s1 && *s2) {
        int c1 = tolower((unsigned char)*s1++);
        int c2 = tolower((unsigned char)*s2++);
        if (c1 != c2) return c1 - c2;
    }
    return tolower((unsigned char)*s1) - tolower((unsigned char)*s2);
}
int strncasecmp(const char *s1, const char *s2, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        int c1 = tolower((unsigned char)s1[i]);
        int c2 = tolower((unsigned char)s2[i]);
        if (c1 != c2 || c1 == 0) return c1 - c2;
    }
    return 0;
}

time_t timegm(struct tm *tm) {
    if (!tm) return (time_t)-1;
    int y = tm->tm_year + 1900;
    int m = tm->tm_mon + 1;
    if (m <= 2) { y -= 1; m += 12; }
    long long days = 365LL * y + y / 4 - y / 100 + y / 400
                   + (153 * (m - 3) + 2) / 5 + tm->tm_mday - 719469LL;
    return (time_t)(days * 86400LL + tm->tm_hour * 3600LL + tm->tm_min * 60LL + tm->tm_sec);
}

int getrlimit(int resource, struct rlimit *rlim) {
    (void)resource;
    if (!rlim) { errno = EINVAL; return -1; }
    rlim->rlim_cur = 1024;
    rlim->rlim_max = 4096;
    return 0;
}
int setrlimit(int resource, const struct rlimit *rlim) {
    (void)resource; (void)rlim;
    return 0;
}

int pthread_condattr_setclock(void *a, clockid_t clk) {
    if (a) *(int *)a = clk;
    return 0;
}
void pthread_exit(void *retval) {
    (void)retval;
    _exit(0);
}

unsigned int if_nametoindex(const char *ifname) {
    if (ifname && strcmp(ifname, "lo") == 0) return 1;
    errno = ENODEV;
    return 0;
}
char *if_indextoname(unsigned int ifindex, char *ifname) {
    if (ifindex == 1 && ifname) {
        strcpy(ifname, "lo");
        return ifname;
    }
    errno = ENODEV;
    return NULL;
}
struct if_nameindex *if_nameindex(void) {
    struct if_nameindex *list = (struct if_nameindex *)calloc(2, sizeof(*list));
    if (!list) return NULL;
    list[0].if_index = 1;
    list[0].if_name = strdup("lo");
    list[1].if_index = 0;
    list[1].if_name = NULL;
    return list;
}
void if_freenameindex(struct if_nameindex *ptr) {
    if (!ptr) return;
    for (size_t i = 0; ptr[i].if_name; ++i) free(ptr[i].if_name);
    free(ptr);
}

int statvfs(const char *path, struct statvfs *buf) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (buf) {
        memset(buf, 0, sizeof(*buf));
        buf->f_bsize = 4096;
        buf->f_frsize = 4096;
        buf->f_blocks = 1024 * 256;
        buf->f_bfree = 1024 * 128;
        buf->f_bavail = 1024 * 128;
        buf->f_files = 65536;
        buf->f_ffree = 32768;
        buf->f_favail = 32768;
        buf->f_namemax = 255;
    }
    return 0;
}
int fstatvfs(int fd, struct statvfs *buf) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    if (buf) {
        memset(buf, 0, sizeof(*buf));
        buf->f_bsize = 4096;
        buf->f_frsize = 4096;
        buf->f_blocks = 1024 * 256;
        buf->f_bfree = 1024 * 128;
        buf->f_bavail = 1024 * 128;
        buf->f_files = 65536;
        buf->f_ffree = 32768;
        buf->f_favail = 32768;
        buf->f_namemax = 255;
    }
    return 0;
}
int statfs(const char *path, struct statfs *buf) {
    struct stat st;
    if (stat(path, &st) != 0) return -1;
    if (buf) {
        memset(buf, 0, sizeof(*buf));
        buf->f_type = 0x01021994UL; /* TMPFS_MAGIC */
        buf->f_bsize = 4096;
        buf->f_frsize = 4096;
        buf->f_blocks = 1024 * 256;
        buf->f_bfree = 1024 * 128;
        buf->f_bavail = 1024 * 128;
        buf->f_files = 65536;
        buf->f_ffree = 32768;
        buf->f_namelen = 255;
    }
    return 0;
}
int fstatfs(int fd, struct statfs *buf) {
    struct stat st;
    if (fstat(fd, &st) != 0) return -1;
    if (buf) {
        memset(buf, 0, sizeof(*buf));
        buf->f_type = 0x01021994UL;
        buf->f_bsize = 4096;
        buf->f_frsize = 4096;
        buf->f_blocks = 1024 * 256;
        buf->f_bfree = 1024 * 128;
        buf->f_bavail = 1024 * 128;
        buf->f_files = 65536;
        buf->f_ffree = 32768;
        buf->f_namelen = 255;
    }
    return 0;
}

long atol(const char *s) { return strtol(s, NULL, 10); }
long long atoll(const char *s) { return strtoll(s, NULL, 10); }

void *memmem(const void *haystack, size_t haystacklen, const void *needle, size_t needlelen) {
    if (needlelen == 0) return (void *)haystack;
    if (!haystack || !needle || needlelen > haystacklen) return NULL;
    const unsigned char *h = (const unsigned char *)haystack;
    const unsigned char *n = (const unsigned char *)needle;
    size_t limit = haystacklen - needlelen;
    for (size_t i = 0; i <= limit; ++i) {
        if (h[i] == n[0] && memcmp(h + i, n, needlelen) == 0) return (void *)(h + i);
    }
    return NULL;
}

int creat(const char *path, mode_t mode) {
    return open(path, O_WRONLY | O_CREAT | O_TRUNC, mode);
}

int gethostname(char *name, size_t len) {
    if (!name || len == 0) { errno = EINVAL; return -1; }
    struct utsname u;
    if (uname(&u) == 0 && u.nodename[0]) {
        strlcpy(name, u.nodename, len);
        return 0;
    }
    strlcpy(name, "vmia", len);
    return 0;
}

int chown(const char *pathname, uid_t owner, gid_t group) {
    return (int)sys_ret(vmia_syscall(NR_FCHOWNAT, AT_FDCWD, (int64_t)(uintptr_t)pathname, owner, group, 0, 0));
}
int lchown(const char *pathname, uid_t owner, gid_t group) {
    return (int)sys_ret(vmia_syscall(NR_FCHOWNAT, AT_FDCWD, (int64_t)(uintptr_t)pathname, owner, group, AT_SYMLINK_NOFOLLOW, 0));
}
int fchown(int fd, uid_t owner, gid_t group) {
    return (int)sys_ret(vmia_syscall(NR_FCHOWN, fd, owner, group, 0, 0, 0));
}
int fsync(int fd) { return (int)sys_ret(vmia_syscall(NR_FSYNC, fd, 0, 0, 0, 0, 0)); }
int fdatasync(int fd) { return (int)sys_ret(vmia_syscall(NR_FDATASYNC, fd, 0, 0, 0, 0, 0)); }
void sync(void) { (void)vmia_syscall(NR_SYNC, 0, 0, 0, 0, 0, 0); }

int inet_aton(const char *cp, struct in_addr *inp) {
    struct in_addr a;
    if (inet_pton(AF_INET, cp, &a) != 1) return 0;
    if (inp) *inp = a;
    return 1;
}

struct servent *getservbyname(const char *name, const char *proto) {
    (void)name; (void)proto;
    return NULL;
}

int bind(int sockfd, const struct sockaddr *addr, socklen_t addrlen) {
    return (int)sys_ret(vmia_syscall(NR_BIND, sockfd, (int64_t)(uintptr_t)addr, addrlen, 0, 0, 0));
}
int listen(int sockfd, int backlog) {
    return (int)sys_ret(vmia_syscall(NR_LISTEN, sockfd, backlog, 0, 0, 0, 0));
}
int shutdown(int sockfd, int how) {
    return (int)sys_ret(vmia_syscall(NR_SHUTDOWN, sockfd, how, 0, 0, 0, 0));
}
int sockatmark(int sockfd) {
    (void)sockfd;
    return 0;
}
__attribute__((weak)) int timingsafe_bcmp(const void *b1, const void *b2, size_t n) {
    const unsigned char *p1 = (const unsigned char *)b1;
    const unsigned char *p2 = (const unsigned char *)b2;
    unsigned int diff = 0;
    for (size_t i = 0; i < n; ++i) diff |= (unsigned int)(p1[i] ^ p2[i]);
    return diff != 0;
}
void explicit_bzero(void *s, size_t n) {
    volatile unsigned char *p = (volatile unsigned char *)s;
    while (n--) *p++ = 0;
}
int getifaddrs(struct ifaddrs **ifap) {
    if (!ifap) { errno = EINVAL; return -1; }
    struct ifaddrs *ifa = (struct ifaddrs *)calloc(1, sizeof(struct ifaddrs));
    struct sockaddr_in *addr = (struct sockaddr_in *)calloc(1, sizeof(struct sockaddr_in));
    struct sockaddr_in *mask = (struct sockaddr_in *)calloc(1, sizeof(struct sockaddr_in));
    char *name = strdup("lo");
    if (!ifa || !addr || !mask || !name) {
        free(ifa); free(addr); free(mask); free(name);
        errno = ENOMEM;
        return -1;
    }
    addr->sin_family = AF_INET;
    addr->sin_addr.s_addr = htonl(0x7f000001u);
    mask->sin_family = AF_INET;
    mask->sin_addr.s_addr = htonl(0xff000000u);
    ifa->ifa_next = NULL;
    ifa->ifa_name = name;
    ifa->ifa_flags = IFF_UP | IFF_LOOPBACK | IFF_RUNNING;
    ifa->ifa_addr = (struct sockaddr *)addr;
    ifa->ifa_netmask = (struct sockaddr *)mask;
    ifa->ifa_ifu.ifu_broadaddr = NULL;
    ifa->ifa_data = NULL;
    *ifap = ifa;
    return 0;
}
void freeifaddrs(struct ifaddrs *ifa) {
    while (ifa) {
        struct ifaddrs *next = ifa->ifa_next;
        free(ifa->ifa_name);
        free(ifa->ifa_addr);
        free(ifa->ifa_netmask);
        free(ifa->ifa_ifu.ifu_broadaddr);
        free(ifa);
        ifa = next;
    }
}
int backtrace(void **buffer, int size) { (void)buffer; (void)size; return 0; }
int sethostname(const char *name, size_t len) {
    return (int)sys_ret(vmia_syscall(161 /* NR_SETHOSTNAME */, (int64_t)(uintptr_t)name, (int64_t)len, 0, 0, 0, 0));
}
int setpgid(pid_t pid, pid_t pgid) {
    return (int)sys_ret(vmia_syscall(154 /* NR_SETPGID */, pid, pgid, 0, 0, 0, 0));
}
pid_t getpgid(pid_t pid) {
    return (pid_t)sys_ret(vmia_syscall(155 /* NR_GETPGID */, pid, 0, 0, 0, 0, 0));
}
int killpg(pid_t pgrp, int sig) {
    if (pgrp < 0) { errno = EINVAL; return -1; }
    return kill(-pgrp, sig);
}
int waitid(idtype_t idtype, id_t id, siginfo_t *infop, int options) {
    return (int)sys_ret(vmia_syscall(95 /* NR_WAITID */, (int64_t)idtype, (int64_t)id, (int64_t)(uintptr_t)infop, options, 0, 0));
}
int sched_getaffinity(pid_t pid, size_t cpusetsize, cpu_set_t *mask) {
    int r = (int)sys_ret(vmia_syscall(123 /* NR_SCHED_GETAFFINITY */, pid, (int64_t)cpusetsize, (int64_t)(uintptr_t)mask, 0, 0, 0));
    if (r < 0 && mask && cpusetsize >= sizeof(unsigned long)) {
        memset(mask, 0, cpusetsize);
        CPU_SET(0, mask);
        return 0;
    }
    return r;
}
int sched_setaffinity(pid_t pid, size_t cpusetsize, const cpu_set_t *mask) {
    return (int)sys_ret(vmia_syscall(122 /* NR_SCHED_SETAFFINITY */, pid, (int64_t)cpusetsize, (int64_t)(uintptr_t)mask, 0, 0, 0));
}
void _Exit(int status) { _exit(status); }
long labs(long x) { return x < 0 ? -x : x; }
long long llabs(long long x) { return x < 0 ? -x : x; }
int eventfd(unsigned int initval, int flags) {
    return (int)sys_ret(vmia_syscall(19 /* NR_EVENTFD2 */, initval, flags, 0, 0, 0, 0));
}
int flock(int fd, int operation) {
    return (int)sys_ret(vmia_syscall(32 /* NR_FLOCK */, fd, operation, 0, 0, 0, 0));
}
int pipe2(int fds[2], int flags) {
    return (int)sys_ret(vmia_syscall(59 /* NR_PIPE2 */, (int64_t)(uintptr_t)fds, flags, 0, 0, 0, 0));
}
ssize_t getrandom(void *buf, size_t buflen, unsigned int flags) {
    return (ssize_t)sys_ret(vmia_syscall(278 /* NR_GETRANDOM */, (int64_t)(uintptr_t)buf, (int64_t)buflen, flags, 0, 0, 0));
}
int getentropy(void *buf, size_t buflen) {
    if (buflen > 256) { errno = EIO; return -1; }
    unsigned char *p = (unsigned char *)buf;
    size_t got = 0;
    while (got < buflen) {
        ssize_t r = getrandom(p + got, buflen - got, 0);
        if (r < 0) { if (errno == EINTR) continue; return -1; }
        got += (size_t)r;
    }
    return 0;
}
int posix_fadvise(int fd, off_t offset, off_t len, int advice) {
    int64_t r = vmia_syscall(223 /* NR_FADVISE64 */, fd, offset, len, advice, 0, 0);
    return r < 0 ? (int)(-r) : 0;
}
ssize_t sendfile(int out_fd, int in_fd, off_t *offset, size_t count) {
    return (ssize_t)sys_ret(vmia_syscall(71 /* NR_SENDFILE */, out_fd, in_fd, (int64_t)(uintptr_t)offset, (int64_t)count, 0, 0));
}
int shmget(int key, size_t size, int shmflg) {
    return (int)sys_ret(vmia_syscall(194 /* NR_SHMGET */, key, (int64_t)size, shmflg, 0, 0, 0));
}
void *shmat(int shmid, const void *shmaddr, int shmflg) {
    int64_t r = vmia_syscall(196 /* NR_SHMAT */, shmid, (int64_t)(uintptr_t)shmaddr, shmflg, 0, 0, 0);
    if (r < 0 && r > -4096) { (void)sys_ret(r); return (void *)-1; }
    return (void *)(uintptr_t)r;
}
int shmdt(const void *shmaddr) {
    return (int)sys_ret(vmia_syscall(197 /* NR_SHMDT */, (int64_t)(uintptr_t)shmaddr, 0, 0, 0, 0, 0));
}
int shmctl(int shmid, int cmd, void *buf) {
    return (int)sys_ret(vmia_syscall(195 /* NR_SHMCTL */, shmid, cmd, (int64_t)(uintptr_t)buf, 0, 0, 0));
}
int ftok(const char *pathname, int proj_id) {
    struct stat st;
    if (stat(pathname, &st) != 0) return -1;
    return (int)(((proj_id & 0xff) << 24) | ((st.st_dev & 0xff) << 16) | (st.st_ino & 0xffff));
}
int pthread_attr_getdetachstate(const void *attr, int *detachstate) {
    (void)attr;
    if (detachstate) *detachstate = 0;
    return 0;
}
int pthread_condattr_init(void *a) { if (a) *(int *)a = 0; return 0; }
int pthread_condattr_destroy(void *a) { (void)a; return 0; }
int pthread_setname_np(uintptr_t thread, const char *name) {
    (void)thread; (void)name;
    return 0;
}
int strcoll_l(const char *s1, const char *s2, locale_t loc) { (void)loc; return strcmp(s1, s2); }
size_t strxfrm_l(char *dest, const char *src, size_t n, locale_t loc) {
    (void)loc;
    size_t len = strlen(src);
    if (dest && n > 0) {
        size_t copy = len < n - 1 ? len : n - 1;
        memcpy(dest, src, copy);
        dest[copy] = '\0';
    }
    return len;
}
int __cxa_thread_atexit(void (*dtor)(void *), void *obj, void *dso_handle) {
    return __cxa_atexit(dtor, obj, dso_handle);
}
int setregid(gid_t rgid, gid_t egid) {
    return (int)sys_ret(vmia_syscall(143 /* NR_SETREGID */, rgid, egid, 0, 0, 0, 0));
}
int setreuid(uid_t ruid, uid_t euid) {
    return (int)sys_ret(vmia_syscall(145 /* NR_SETREUID */, ruid, euid, 0, 0, 0, 0));
}
int accept4(int sockfd, struct sockaddr *addr, socklen_t *addrlen, int flags) {
    return (int)sys_ret(vmia_syscall(242 /* NR_ACCEPT4 */, sockfd, (int64_t)(uintptr_t)addr, (int64_t)(uintptr_t)addrlen, flags, 0, 0));
}
int sigtimedwait(const sigset_t *set, siginfo_t *info, const struct timespec *timeout) {
    return (int)sys_ret(vmia_syscall(137 /* NR_RT_SIGTIMEDWAIT */, (int64_t)(uintptr_t)set, (int64_t)(uintptr_t)info, (int64_t)(uintptr_t)timeout, 8, 0, 0));
}
int sigwait(const sigset_t *set, int *sig) {
    siginfo_t si;
    int r = sigtimedwait(set, &si, NULL);
    if (r < 0) return errno;
    if (sig) *sig = r;
    return 0;
}
int mkfifo(const char *pathname, mode_t mode) {
    return (int)sys_ret(vmia_syscall(33 /* NR_MKNODAT */, AT_FDCWD, (int64_t)(uintptr_t)pathname, (int64_t)(mode | S_IFIFO), 0, 0, 0));
}
int madvise(void *addr, size_t length, int advice) {
    return (int)sys_ret(vmia_syscall(233 /* NR_MADVISE */, (int64_t)(uintptr_t)addr, (int64_t)length, advice, 0, 0, 0));
}
static int g_grent_pos = 0;
void setgrent(void) { g_grent_pos = 0; }
struct group *getgrent(void) {
    if (g_grent_pos > 0) return NULL;
    g_grent_pos = 1;
    return getgrgid(getgid());
}
void endgrent(void) { g_grent_pos = 0; }
int prctl(int option, ...) {
    va_list ap;
    va_start(ap, option);
    unsigned long a2 = va_arg(ap, unsigned long);
    unsigned long a3 = va_arg(ap, unsigned long);
    unsigned long a4 = va_arg(ap, unsigned long);
    unsigned long a5 = va_arg(ap, unsigned long);
    va_end(ap);
    return (int)sys_ret(vmia_syscall(167 /* NR_PRCTL */, option, (int64_t)a2, (int64_t)a3, (int64_t)a4, (int64_t)a5, 0));
}
int sigaltstack(const stack_t *ss, stack_t *old_ss) {
    (void)ss;
    if (old_ss) { old_ss->ss_sp = NULL; old_ss->ss_flags = SS_DISABLE; old_ss->ss_size = 0; }
    return 0;
}
char **backtrace_symbols(void *const *buffer, int size) { (void)buffer; (void)size; return NULL; }
void backtrace_symbols_fd(void *const *buffer, int size, int fd) { (void)buffer; (void)size; (void)fd; }
int getsockname(int sockfd, struct sockaddr *addr, socklen_t *addrlen) {
    return (int)sys_ret(vmia_syscall(NR_GETSOCKNAME, sockfd, (int64_t)(uintptr_t)addr, (int64_t)(uintptr_t)addrlen, 0, 0, 0));
}
int getpeername(int sockfd, struct sockaddr *addr, socklen_t *addrlen) {
    return (int)sys_ret(vmia_syscall(NR_GETPEERNAME, sockfd, (int64_t)(uintptr_t)addr, (int64_t)(uintptr_t)addrlen, 0, 0, 0));
}
int setsockopt(int sockfd, int level, int optname, const void *optval, socklen_t optlen) {
    return (int)sys_ret(vmia_syscall(NR_SETSOCKOPT, sockfd, level, optname, (int64_t)(uintptr_t)optval, optlen, 0));
}
ssize_t sendto(int sockfd, const void *buf, size_t len, int flags, const struct sockaddr *dest_addr, socklen_t addrlen) {
    return (ssize_t)sys_ret(vmia_syscall(NR_SENDTO, sockfd, (int64_t)(uintptr_t)buf, (int64_t)len, flags, (int64_t)(uintptr_t)dest_addr, addrlen));
}
ssize_t recvfrom(int sockfd, void *buf, size_t len, int flags, struct sockaddr *src_addr, socklen_t *addrlen) {
    return (ssize_t)sys_ret(vmia_syscall(NR_RECVFROM, sockfd, (int64_t)(uintptr_t)buf, (int64_t)len, flags, (int64_t)(uintptr_t)src_addr, (int64_t)(uintptr_t)addrlen));
}
ssize_t send(int sockfd, const void *buf, size_t len, int flags) {
    return sendto(sockfd, buf, len, flags, NULL, 0);
}
ssize_t recv(int sockfd, void *buf, size_t len, int flags) {
    return recvfrom(sockfd, buf, len, flags, NULL, NULL);
}
int socketpair(int domain, int type, int protocol, int sv[2]) {
    return (int)sys_ret(vmia_syscall(NR_SOCKETPAIR, domain, type, protocol, (int64_t)(uintptr_t)sv, 0, 0));
}

FILE *setmntent(const char *filename, const char *type) {
    return fopen(filename, type);
}
int endmntent(FILE *stream) {
    if (stream) fclose(stream);
    return 1;
}
struct mntent *getmntent_r(FILE *stream, struct mntent *mntbuf, char *buf, int buflen) {
    if (!stream || !mntbuf || !buf || buflen <= 0) return NULL;
    while (fgets(buf, buflen, stream)) {
        char *p = buf;
        while (*p == ' ' || *p == '\t') ++p;
        if (*p == '\0' || *p == '#' || *p == '\n') continue;
        char *fields[6] = {0};
        int nf = 0;
        while (*p && nf < 6) {
            fields[nf++] = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r') ++p;
            if (*p) *p++ = '\0';
            while (*p == ' ' || *p == '\t') ++p;
        }
        if (nf < 4) continue;
        mntbuf->mnt_fsname = fields[0];
        mntbuf->mnt_dir = fields[1];
        mntbuf->mnt_type = fields[2];
        mntbuf->mnt_opts = fields[3];
        mntbuf->mnt_freq = nf > 4 ? atoi(fields[4]) : 0;
        mntbuf->mnt_passno = nf > 5 ? atoi(fields[5]) : 0;
        return mntbuf;
    }
    return NULL;
}
struct mntent *getmntent(FILE *stream) {
    static struct mntent m;
    static char buf[1024];
    return getmntent_r(stream, &m, buf, (int)sizeof(buf));
}
char *hasmntopt(const struct mntent *mnt, const char *opt) {
    if (!mnt || !mnt->mnt_opts || !opt) return NULL;
    return strstr(mnt->mnt_opts, opt);
}

// ---- Dynamic linking (dlopen / dlsym / dlclose / dlerror) --------------------------------------
static char g_dlerror_buf[256];
static int g_dlerror_pending = 0;

void *dlopen(const char *filename, int flags) {
    g_dlerror_buf[0] = '\0';
    g_dlerror_pending = 0;
    int64_t r = vmia_syscall(NR_VMIA_DLOPEN, (int64_t)(uintptr_t)filename, flags,
                             (int64_t)(uintptr_t)g_dlerror_buf, (int64_t)sizeof(g_dlerror_buf), 0, 0);
    if (r <= 0) {
        if (g_dlerror_buf[0] == '\0') strcpy(g_dlerror_buf, "dlopen failed");
        g_dlerror_pending = 1;
        return NULL;
    }
    return (void *)(uintptr_t)r;
}

void *dlsym(void *handle, const char *symbol) {
    g_dlerror_buf[0] = '\0';
    g_dlerror_pending = 0;
    int64_t r = vmia_syscall(NR_VMIA_DLSYM, (int64_t)(uintptr_t)handle, (int64_t)(uintptr_t)symbol,
                             (int64_t)(uintptr_t)g_dlerror_buf, (int64_t)sizeof(g_dlerror_buf), 0, 0);
    if (r == 0) {
        if (g_dlerror_buf[0] != '\0') g_dlerror_pending = 1;
        return NULL;
    }
    return (void *)(uintptr_t)r;
}

int dlclose(void *handle) {
    g_dlerror_buf[0] = '\0';
    g_dlerror_pending = 0;
    int64_t r = vmia_syscall(NR_VMIA_DLCLOSE, (int64_t)(uintptr_t)handle, 0, 0, 0, 0, 0);
    if (r < 0) {
        strcpy(g_dlerror_buf, "dlclose: invalid handle");
        g_dlerror_pending = 1;
        return -1;
    }
    return 0;
}

char *dlerror(void) {
    if (!g_dlerror_pending) return NULL;
    g_dlerror_pending = 0;
    return g_dlerror_buf;
}

int dladdr(const void *addr, Dl_info *info) {
    (void)addr; (void)info;
    return 0;
}

void warnx(const char *fmt, ...) {
    if (fmt) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }
    fputc('\n', stderr);
}
void warn(const char *fmt, ...) {
    int e = errno;
    if (fmt) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fprintf(stderr, ": "); }
    fprintf(stderr, "%s\n", strerror(e));
}
void errx(int eval, const char *fmt, ...) {
    if (fmt) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); }
    fputc('\n', stderr);
    exit(eval);
}
void err(int eval, const char *fmt, ...) {
    int e = errno;
    if (fmt) { va_list ap; va_start(ap, fmt); vfprintf(stderr, fmt, ap); va_end(ap); fprintf(stderr, ": "); }
    fprintf(stderr, "%s\n", strerror(e));
    exit(eval);
}

int fchmod(int fd, mode_t mode) {
    return (int)sys_ret(vmia_syscall(NR_FCHMOD, fd, mode, 0, 0, 0, 0));
}

char *strsep(char **stringp, const char *delim) {
    if (!stringp || !*stringp) return NULL;
    char *s = *stringp;
    char *p = s;
    while (*p) {
        if (strchr(delim, *p)) {
            *p = '\0';
            *stringp = p + 1;
            return s;
        }
        ++p;
    }
    *stringp = NULL;
    return s;
}

long syscall(long number, ...) {
    va_list ap;
    va_start(ap, number);
    int64_t a0 = va_arg(ap, long);
    int64_t a1 = va_arg(ap, long);
    int64_t a2 = va_arg(ap, long);
    int64_t a3 = va_arg(ap, long);
    int64_t a4 = va_arg(ap, long);
    int64_t a5 = va_arg(ap, long);
    va_end(ap);
    return (long)sys_ret(vmia_syscall(number, a0, a1, a2, a3, a4, a5));
}

int shm_open(const char *name, int oflag, mode_t mode) {
    if (!name) { errno = EINVAL; return -1; }
    while (*name == '/') ++name;
    char path[256];
    snprintf(path, sizeof(path), "/tmp/vmia_shm_%s", name);
    return open(path, oflag | O_CLOEXEC, mode);
}

int shm_unlink(const char *name) {
    if (!name) { errno = EINVAL; return -1; }
    while (*name == '/') ++name;
    char path[256];
    snprintf(path, sizeof(path), "/tmp/vmia_shm_%s", name);
    return unlink(path);
}

// ---- Priority, legacy netdb, xlocale, and wide stdio --------------------------------------------
int getpriority(int which, unsigned int who) {
    int64_t r = vmia_syscall(NR_GETPRIORITY, which, who, 0, 0, 0, 0);
    if (r < 0) {
        errno = linux_errno_to_guest((int)-r);
        return -1;
    }
    return 20 - (int)r;
}
int setpriority(int which, unsigned int who, int prio) {
    return (int)sys_ret(vmia_syscall(NR_SETPRIORITY, which, who, prio, 0, 0, 0));
}
pid_t setsid(void) {
    return (pid_t)sys_ret(vmia_syscall(NR_SETSID, 0, 0, 0, 0, 0, 0));
}
pid_t getpgrp(void) {
    return (pid_t)sys_ret(vmia_syscall(NR_GETPGID, 0, 0, 0, 0, 0, 0));
}
pid_t getsid(pid_t pid) {
    return (pid_t)sys_ret(vmia_syscall(NR_GETSID, pid, 0, 0, 0, 0, 0));
}

long timezone = 0;
int daylight = 0;
char *tzname[2] = {"UTC", "UTC"};
void tzset(void) {}

typedef struct {
    FILE *fp;
    pid_t pid;
} vmia_popen_entry_t;
static vmia_popen_entry_t g_popen_table[16];

FILE *popen(const char *command, const char *type) {
    if (!command || !type || (type[0] != 'r' && type[0] != 'w')) {
        errno = EINVAL;
        return NULL;
    }
    int slot = -1;
    for (int i = 0; i < 16; ++i) {
        if (!g_popen_table[i].fp) { slot = i; break; }
    }
    if (slot < 0) { errno = EMFILE; return NULL; }
    int pfd[2];
    if (pipe(pfd) < 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(pfd[0]);
        close(pfd[1]);
        return NULL;
    }
    if (pid == 0) {
        if (type[0] == 'r') {
            close(pfd[0]);
            dup2(pfd[1], 1);
            close(pfd[1]);
        } else {
            close(pfd[1]);
            dup2(pfd[0], 0);
            close(pfd[0]);
        }
        char *argv[4];
        argv[0] = "sh";
        argv[1] = "-c";
        argv[2] = (char *)command;
        argv[3] = NULL;
        execve("/bin/sh", argv, __environ);
        _exit(127);
    }
    int keep = (type[0] == 'r') ? pfd[0] : pfd[1];
    int drop = (type[0] == 'r') ? pfd[1] : pfd[0];
    close(drop);
    FILE *fp = fdopen(keep, type);
    if (!fp) {
        close(keep);
        int st = 0;
        waitpid(pid, &st, 0);
        return NULL;
    }
    g_popen_table[slot].fp = fp;
    g_popen_table[slot].pid = pid;
    return fp;
}

int pclose(FILE *stream) {
    if (!stream) { errno = EINVAL; return -1; }
    pid_t pid = -1;
    for (int i = 0; i < 16; ++i) {
        if (g_popen_table[i].fp == stream) {
            pid = g_popen_table[i].pid;
            g_popen_table[i].fp = NULL;
            g_popen_table[i].pid = 0;
            break;
        }
    }
    fclose(stream);
    if (pid <= 0) { errno = ECHILD; return -1; }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
}

#undef setjmp
int setjmp(jmp_buf env) {
    (void)env;
    return 0;
}

extern float strtof(const char *nptr, char **endptr);
extern long double strtold(const char *nptr, char **endptr);
float strtof_l(const char *nptr, char **endptr, void *loc) {
    (void)loc;
    return strtof(nptr, endptr);
}
long double strtold_l(const char *nptr, char **endptr, void *loc) {
    (void)loc;
    return strtold(nptr, endptr);
}

static struct hostent g_hostent;
static char g_hostent_name[256];
static struct in_addr g_hostent_addr;
static char *g_hostent_addr_list[2];
static char *g_hostent_aliases[1] = {NULL};

struct hostent *gethostbyname(const char *name) {
    if (!name) { h_errno = HOST_NOT_FOUND; return NULL; }
    struct addrinfo hints;
    memset(&hints, 0, sizeof(hints));
    hints.ai_family = AF_INET;
    struct addrinfo *res = NULL;
    if (getaddrinfo(name, NULL, &hints, &res) != 0 || !res) {
        h_errno = HOST_NOT_FOUND;
        return NULL;
    }
    const struct sockaddr_in *sin = (const struct sockaddr_in *)res->ai_addr;
    g_hostent_addr = sin->sin_addr;
    size_t nlen = strlen(name);
    if (nlen >= sizeof(g_hostent_name)) nlen = sizeof(g_hostent_name) - 1;
    memcpy(g_hostent_name, name, nlen);
    g_hostent_name[nlen] = '\0';
    freeaddrinfo(res);
    g_hostent_addr_list[0] = (char *)&g_hostent_addr;
    g_hostent_addr_list[1] = NULL;
    g_hostent.h_name = g_hostent_name;
    g_hostent.h_aliases = g_hostent_aliases;
    g_hostent.h_addrtype = AF_INET;
    g_hostent.h_length = (int)sizeof(struct in_addr);
    g_hostent.h_addr_list = g_hostent_addr_list;
    h_errno = 0;
    return &g_hostent;
}

struct hostent *gethostbyaddr(const void *addr, socklen_t len, int type) {
    if (!addr || type != AF_INET || len != sizeof(struct in_addr)) {
        h_errno = HOST_NOT_FOUND;
        return NULL;
    }
    struct sockaddr_in sin;
    memset(&sin, 0, sizeof(sin));
    sin.sin_family = AF_INET;
    memcpy(&sin.sin_addr, addr, sizeof(struct in_addr));
    if (getnameinfo((const struct sockaddr *)&sin, sizeof(sin),
                    g_hostent_name, sizeof(g_hostent_name), NULL, 0, 0) != 0) {
        h_errno = HOST_NOT_FOUND;
        return NULL;
    }
    memcpy(&g_hostent_addr, addr, sizeof(struct in_addr));
    g_hostent_addr_list[0] = (char *)&g_hostent_addr;
    g_hostent_addr_list[1] = NULL;
    g_hostent.h_name = g_hostent_name;
    g_hostent.h_aliases = g_hostent_aliases;
    g_hostent.h_addrtype = AF_INET;
    g_hostent.h_length = (int)sizeof(struct in_addr);
    g_hostent.h_addr_list = g_hostent_addr_list;
    h_errno = 0;
    return &g_hostent;
}

struct servent *getservbyport(int port, const char *proto) {
    (void)port; (void)proto;
    return NULL;
}

extern long wcstol(const wchar_t *nptr, wchar_t **endptr, int base);
extern unsigned long wcstoul(const wchar_t *nptr, wchar_t **endptr, int base);
extern double wcstod(const wchar_t *nptr, wchar_t **endptr);
// Standalone vswscanf/swscanf defined below (avoids musl vswscanf -> vfwscanf recursion).

long strtol_l(const char *nptr, char **endptr, int base, void *loc) {
    (void)loc;
    return strtol(nptr, endptr, base);
}
unsigned long strtoul_l(const char *nptr, char **endptr, int base, void *loc) {
    (void)loc;
    return strtoul(nptr, endptr, base);
}
long long strtoll_l(const char *nptr, char **endptr, int base, void *loc) {
    (void)loc;
    return strtoll(nptr, endptr, base);
}
unsigned long long strtoull_l(const char *nptr, char **endptr, int base, void *loc) {
    (void)loc;
    return strtoull(nptr, endptr, base);
}
long wcstol_l(const wchar_t *nptr, wchar_t **endptr, int base, void *loc) {
    (void)loc;
    return wcstol(nptr, endptr, base);
}
unsigned long wcstoul_l(const wchar_t *nptr, wchar_t **endptr, int base, void *loc) {
    (void)loc;
    return wcstoul(nptr, endptr, base);
}
double wcstod_l(const wchar_t *nptr, wchar_t **endptr, void *loc) {
    (void)loc;
    return wcstod(nptr, endptr);
}

static size_t vmia_wc_to_utf8(wchar_t wc, char out[4]) {
    uint32_t cp = (uint32_t)wc;
    if (cp < 0x80) {
        out[0] = (char)cp;
        return 1;
    } else if (cp < 0x800) {
        out[0] = (char)(0xC0 | (cp >> 6));
        out[1] = (char)(0x80 | (cp & 0x3F));
        return 2;
    } else if (cp < 0x10000) {
        out[0] = (char)(0xE0 | (cp >> 12));
        out[1] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[2] = (char)(0x80 | (cp & 0x3F));
        return 3;
    } else {
        out[0] = (char)(0xF0 | (cp >> 18));
        out[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[2] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[3] = (char)(0x80 | (cp & 0x3F));
        return 4;
    }
}

int vswprintf(wchar_t *wcs, size_t maxlen, const wchar_t *format, va_list args) {
    if (!format) return -1;
    size_t pos = 0;
    va_list ap;
    va_copy(ap, args);
    for (const wchar_t *p = format; *p; ++p) {
        if (*p != L'%') {
            if (wcs && pos + 1 < maxlen) wcs[pos] = *p;
            ++pos;
            continue;
        }
        ++p;
        if (*p == L'%') {
            if (wcs && pos + 1 < maxlen) wcs[pos] = L'%';
            ++pos;
            continue;
        }
        char spec[64];
        size_t si = 0;
        spec[si++] = '%';
        int is_long = 0;
        int is_llong = 0;
        while (*p && si + 4 < sizeof(spec)) {
            wchar_t c = *p;
            if (c == L'-' || c == L'+' || c == L' ' || c == L'#' || c == L'0' ||
                (c >= L'0' && c <= L'9') || c == L'.') {
                spec[si++] = (char)c;
                ++p;
            } else if (c == L'*') {
                int v = va_arg(ap, int);
                int w = snprintf(spec + si, sizeof(spec) - si, "%d", v);
                if (w > 0) si += (size_t)w;
                ++p;
            } else if (c == L'l') {
                if (is_long) is_llong = 1;
                is_long = 1;
                spec[si++] = 'l';
                ++p;
            } else if (c == L'h' || c == L'z' || c == L'j' || c == L't') {
                spec[si++] = (char)c;
                ++p;
            } else {
                break;
            }
        }
        if (!*p) break;
        wchar_t conv = *p;
        if (conv == L's' && is_long) {
            const wchar_t *ws = va_arg(ap, const wchar_t *);
            if (!ws) ws = L"(null)";
            for (; *ws; ++ws) {
                if (wcs && pos + 1 < maxlen) wcs[pos] = *ws;
                ++pos;
            }
        } else if (conv == L's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            for (; *s; ++s) {
                if (wcs && pos + 1 < maxlen) wcs[pos] = (wchar_t)(unsigned char)*s;
                ++pos;
            }
        } else if (conv == L'c') {
            wchar_t ch = (wchar_t)va_arg(ap, int);
            if (wcs && pos + 1 < maxlen) wcs[pos] = ch;
            ++pos;
        } else {
            spec[si++] = (char)conv;
            spec[si] = '\0';
            char tmp[256];
            int n = 0;
            if (conv == L'f' || conv == L'F' || conv == L'e' || conv == L'E' ||
                conv == L'g' || conv == L'G' || conv == L'a' || conv == L'A') {
                double dv = va_arg(ap, double);
                n = snprintf(tmp, sizeof(tmp), spec, dv);
            } else if (conv == L'p') {
                void *pv = va_arg(ap, void *);
                n = snprintf(tmp, sizeof(tmp), spec, pv);
            } else if (is_llong) {
                long long lv = va_arg(ap, long long);
                n = snprintf(tmp, sizeof(tmp), spec, lv);
            } else if (is_long) {
                long lv = va_arg(ap, long);
                n = snprintf(tmp, sizeof(tmp), spec, lv);
            } else {
                int iv = va_arg(ap, int);
                n = snprintf(tmp, sizeof(tmp), spec, iv);
            }
            for (int i = 0; i < n && i < (int)sizeof(tmp); ++i) {
                if (wcs && pos + 1 < maxlen) wcs[pos] = (wchar_t)(unsigned char)tmp[i];
                ++pos;
            }
        }
    }
    va_end(ap);
    if (wcs && maxlen > 0) {
        wcs[pos < maxlen ? pos : maxlen - 1] = 0;
    }
    if (maxlen > 0 && pos >= maxlen) return -1;
    return (int)pos;
}

int swprintf(wchar_t *wcs, size_t maxlen, const wchar_t *format, ...) {
    va_list ap;
    va_start(ap, format);
    int r = vswprintf(wcs, maxlen, format, ap);
    va_end(ap);
    return r;
}

int vfwprintf(FILE *stream, const wchar_t *format, va_list args) {
    if (!stream || !format) return -1;
    size_t cap = 1024;
    wchar_t *wbuf = (wchar_t *)malloc(cap * sizeof(wchar_t));
    if (!wbuf) return -1;
    int n = -1;
    for (int attempt = 0; attempt < 6; ++attempt) {
        va_list ap;
        va_copy(ap, args);
        n = vswprintf(wbuf, cap, format, ap);
        va_end(ap);
        if (n >= 0) break;
        cap *= 2;
        wchar_t *nb = (wchar_t *)realloc(wbuf, cap * sizeof(wchar_t));
        if (!nb) { free(wbuf); return -1; }
        wbuf = nb;
    }
    if (n > 0) {
        for (int i = 0; i < n; ++i) {
            char utf8[4];
            size_t len = vmia_wc_to_utf8(wbuf[i], utf8);
            if (fwrite(utf8, 1, len, stream) != len) {
                free(wbuf);
                return -1;
            }
        }
    }
    free(wbuf);
    return n;
}

int fwprintf(FILE *stream, const wchar_t *format, ...) {
    va_list ap;
    va_start(ap, format);
    int r = vfwprintf(stream, format, ap);
    va_end(ap);
    return r;
}

int vwprintf(const wchar_t *format, va_list args) {
    return vfwprintf(stdout, format, args);
}

int wprintf(const wchar_t *format, ...) {
    va_list ap;
    va_start(ap, format);
    int r = vfwprintf(stdout, format, ap);
    va_end(ap);
    return r;
}

int vswscanf(const wchar_t *wcs, const wchar_t *format, va_list args) {
    if (!wcs || !format) return -1;
    char sbuf[1024], fbuf[256];
    size_t i = 0;
    for (; wcs[i] && i + 1 < sizeof(sbuf); ++i)
        sbuf[i] = (wcs[i] >= 0 && wcs[i] < 128) ? (char)wcs[i] : '?';
    sbuf[i] = '\0';
    size_t j = 0;
    for (; format[j] && j + 1 < sizeof(fbuf); ++j)
        fbuf[j] = (format[j] >= 0 && format[j] < 128) ? (char)format[j] : '?';
    fbuf[j] = '\0';
    return vsscanf(sbuf, fbuf, args);
}

int swscanf(const wchar_t *wcs, const wchar_t *format, ...) {
    va_list ap;
    va_start(ap, format);
    int r = vswscanf(wcs, format, ap);
    va_end(ap);
    return r;
}

int vfwscanf(FILE *stream, const wchar_t *format, va_list args) {
    if (!stream || !format) return -1;
    char line[1024];
    if (!fgets(line, sizeof(line), stream)) return -1;
    wchar_t wline[1024];
    size_t i = 0;
    for (; line[i] && i + 1 < sizeof(wline) / sizeof(wline[0]); ++i) {
        wline[i] = (wchar_t)(unsigned char)line[i];
    }
    wline[i] = 0;
    return vswscanf(wline, format, args);
}

int fwscanf(FILE *stream, const wchar_t *format, ...) {
    va_list ap;
    va_start(ap, format);
    int r = vfwscanf(stream, format, ap);
    va_end(ap);
    return r;
}

int vwscanf(const wchar_t *format, va_list args) {
    return vfwscanf(stdin, format, args);
}

int wscanf(const wchar_t *format, ...) {
    va_list ap;
    va_start(ap, format);
    int r = vfwscanf(stdin, format, ap);
    va_end(ap);
    return r;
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
    if (count == 0) {
        g_env_ptrs[count++] = "HOME=/root";
        g_env_ptrs[count++] = "PATH=/bin:/usr/bin";
        g_env_ptrs[count++] = "LANG=C.UTF-8";
        g_env_ptrs[count++] = "XDG_CONFIG_HOME=/root/.config";
        g_env_ptrs[count++] = "XDG_DATA_DIRS=/usr/share";
        if (access("/etc/fonts/fonts.conf", F_OK) == 0)
            g_env_ptrs[count++] = "FONTCONFIG_FILE=/etc/fonts/fonts.conf";
        if (access("/etc/xkb", F_OK) == 0)
            g_env_ptrs[count++] = "XKB_CONFIG_ROOT=/etc/xkb";
        if (access("/run/vmia/wayland-0", F_OK) == 0) {
            g_env_ptrs[count++] = "XDG_RUNTIME_DIR=/run/vmia";
            g_env_ptrs[count++] = "WAYLAND_DISPLAY=wayland-0";
            g_env_ptrs[count++] = "GDK_BACKEND=wayland";
        }
    }
    g_env_ptrs[count] = NULL;
    __environ = g_env_ptrs;
}

static char g_cmdline_buf[4096];
static char *g_argv_ptrs[128];

static int vmia_init_argv(void) {
    int argc = 0;
    int fd = open("/proc/self/cmdline", O_RDONLY, 0);
    if (fd >= 0) {
        ssize_t n = read(fd, g_cmdline_buf, sizeof(g_cmdline_buf) - 1);
        close(fd);
        if (n > 0) {
            g_cmdline_buf[n] = '\0';
            for (ssize_t i = 0; i < n && argc + 1 < 128; ) {
                if (g_cmdline_buf[i] != '\0') {
                    g_argv_ptrs[argc++] = &g_cmdline_buf[i];
                    while (i < n && g_cmdline_buf[i] != '\0') ++i;
                }
                ++i;
            }
        }
    }
    if (argc == 0) g_argv_ptrs[argc++] = "guest.wasm";
    g_argv_ptrs[argc] = NULL;
    return argc;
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

extern void __wasm_call_ctors(void) __attribute__((weak));
__attribute__((weak)) int main(int argc, char **argv) { (void)argc; (void)argv; return 0; }
__attribute__((weak)) int __main_argc_argv(int argc, char **argv) {
    return main(argc, argv);
}
static int g_vmia_ctors_done = 0;
void _start(void) {
    if (!g_vmia_ctors_done) {
        g_vmia_ctors_done = 1;
        vmia_init_environ();
        if (__wasm_call_ctors) __wasm_call_ctors();
    }
    int argc = vmia_init_argv();
    int rc = __main_argc_argv(argc, g_argv_ptrs);
    exit(rc);
}
