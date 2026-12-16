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
#include "include/sys/statvfs.h"
#include "include/sys/vfs.h"
#include "include/sched.h"
#include "include/mntent.h"
#include "include/dlfcn.h"
#include "include/termios.h"

__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

__attribute__((import_module("vmia"), import_name("syscall_noblock")))
extern int64_t vmia_syscall_noblock(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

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
    NR_SYMLINKAT = 36,
    NR_LINKAT = 37,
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
    NR_EXIT_GROUP = 94,
    NR_NANOSLEEP = 101,
    NR_CLOCK_GETTIME = 113,
    NR_SCHED_YIELD = 124,
    NR_KILL = 129,
    NR_UNAME = 160,
    NR_GETPID = 172,
    NR_GETPPID = 173,
    NR_GETUID = 174,
    NR_GETEUID = 175,
    NR_GETGID = 176,
    NR_GETEGID = 177,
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
        case 1:   return EPERM;
        case 2:   return ENOENT;
        case 3:   return ESRCH;
        case 4:   return EINTR;
        case 5:   return EIO;
        case 7:   return E2BIG;
        case 8:   return ENOEXEC;
        case 9:   return EBADF;
        case 10:  return ECHILD;
        case 11:  return EAGAIN;
        case 12:  return ENOMEM;
        case 13:  return EACCES;
        case 14:  return EFAULT;
        case 16:  return EBUSY;
        case 17:  return EEXIST;
        case 18:  return EXDEV;
        case 19:  return ENODEV;
        case 20:  return ENOTDIR;
        case 21:  return EISDIR;
        case 22:  return EINVAL;
        case 24:  return EMFILE;
        case 28:  return ENOSPC;
        case 29:  return ESPIPE;
        case 30:  return EROFS;
        case 32:  return EPIPE;
        case 34:  return ERANGE;
        case 36:  return ENAMETOOLONG;
        case 38:  return ENOSYS;
        case 39:  return ENOTEMPTY;
        case 40:  return ELOOP;
        case 71:  return EPROTO;
        case 75:  return EOVERFLOW;
        case 84:  return EILSEQ;
        case 88:  return ENOTSOCK;
        case 90:  return EMSGSIZE;
        case 91:  return EPROTOTYPE;
        case 92:  return ENOPROTOOPT;
        case 93:  return EPROTONOSUPPORT;
        case 95:  return EOPNOTSUPP;
        case 97:  return EAFNOSUPPORT;
        case 98:  return EADDRINUSE;
        case 99:  return EADDRNOTAVAIL;
        case 100: return ENETDOWN;
        case 101: return ENETUNREACH;
        case 102: return ENETRESET;
        case 103: return ECONNABORTED;
        case 104: return ECONNRESET;
        case 105: return ENOBUFS;
        case 106: return EISCONN;
        case 107: return ENOTCONN;
        case 110: return ETIMEDOUT;
        case 111: return ECONNREFUSED;
        case 113: return EHOSTUNREACH;
        case 114: return EALREADY;
        case 115: return EINPROGRESS;
        default:  return e;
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
// With bulk memory (the SDK's -mcpu=generic has it), LLVM lowers these builtins to one memory.copy
// or memory.fill instruction, which the engine runs at its own memcpy's speed (memory.copy has
// memmove's semantics); never to a call of these functions. A byte loop here cost the Zstandard
// decoder 1.6 times plain WASI's time in the same V8 (tests/perf, "Same source, five ways").
#if defined(__wasm_bulk_memory__)
void *memcpy(void *dst, const void *src, size_t n) { return __builtin_memmove(dst, src, n); }
void *memmove(void *dst, const void *src, size_t n) { return __builtin_memmove(dst, src, n); }
void *memset(void *dst, int c, size_t n) { return __builtin_memset(dst, c, n); }
#else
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
#endif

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
// Strict O(n + m) KMP substring search (zero worst-case O(n*m) blowup).
static void *vmia_kmp_search(const unsigned char *h, size_t hlen,
                             const unsigned char *n, size_t nlen) {
    if (nlen == 0) return (void *)h;
    if (nlen > hlen) return NULL;
    if (nlen == 1) return memchr(h, n[0], hlen);
    size_t stack_pi[64];
    size_t *pi = stack_pi;
    if (nlen > 64) {
        pi = (size_t *)malloc(nlen * sizeof(size_t));
        if (!pi) {
            for (size_t i = 0; i <= hlen - nlen; ++i) {
                if (h[i] == n[0] && memcmp(h + i, n, nlen) == 0) return (void *)(h + i);
            }
            return NULL;
        }
    }
    pi[0] = 0;
    for (size_t i = 1, k = 0; i < nlen; ++i) {
        while (k > 0 && n[k] != n[i]) k = pi[k - 1];
        if (n[k] == n[i]) ++k;
        pi[i] = k;
    }
    void *found = NULL;
    for (size_t i = 0, k = 0; i < hlen; ++i) {
        while (k > 0 && n[k] != h[i]) k = pi[k - 1];
        if (n[k] == h[i]) ++k;
        if (k == nlen) {
            found = (void *)(h + i + 1 - nlen);
            break;
        }
    }
    if (pi != stack_pi) free(pi);
    return found;
}

char *strstr(const char *h, const char *n) {
    if (!*n) return (char *)h;
    return (char *)vmia_kmp_search((const unsigned char *)h, strlen(h),
                                   (const unsigned char *)n, strlen(n));
}
char *strerror(int errnum) { (void)errnum; return "error"; }

// ---- Allocator (O(1) segregated free-lists over WASM memory.grow) -------------------------------
#define VMIA_ALLOC_BUCKETS     26
#define VMIA_BLOCK_LIVE_MAGIC  0x564d414cu /* "VMAL" */
#define VMIA_BLOCK_FREE_MAGIC  0x564d4652u /* "VMFR" */
#define VMIA_BLOCK_ALIGN_MAGIC 0x564d4147u /* "VMAG" */

typedef struct Block {
    size_t size;          // usable payload size (power-of-two bucket size for regular blocks)
    uint32_t magic;       // LIVE / FREE / ALIGN
    struct Block *next;   // next free block in bucket (or real Block* for ALIGN wrapper)
    size_t _pad;          // keeps sizeof(Block) == 16 on wasm32
} Block;

static Block *g_free_buckets[VMIA_ALLOC_BUCKETS];
static uintptr_t g_brk = 0;
static uintptr_t g_brk_end = 0;

static unsigned vmia_size_to_bucket(size_t size, size_t *out_cap) {
    size_t cap = 16;
    unsigned idx = 0;
    while (cap < size && idx + 1 < VMIA_ALLOC_BUCKETS) {
        cap <<= 1;
        ++idx;
    }
    if (cap < size) {
        cap = (size + 15u) & ~(size_t)15u;
    }
    *out_cap = cap;
    return idx;
}

static void *sbrk_wasm(size_t need) {
    if (need > ((size_t)-1) - 16u) return NULL;
    need = (need + 15u) & ~(size_t)15u;
    if (!g_brk) {
        size_t pages = (need + 65535u) >> 16;
        if (pages < 4) pages = 4;
        long prev = __builtin_wasm_memory_grow(0, pages);
        if (prev < 0) return NULL;
        g_brk = (uintptr_t)prev << 16;
        g_brk_end = g_brk + (pages << 16);
    }
    if (need > g_brk_end - g_brk) {
        uintptr_t cur_top = (uintptr_t)__builtin_wasm_memory_size(0) << 16;
        size_t avail = (cur_top == g_brk_end) ? (size_t)(g_brk_end - g_brk) : 0;
        size_t deficit = need - avail;
        size_t extra = (deficit + 65535u) >> 16;
        if (extra < 4) extra = 4;
        long prev = __builtin_wasm_memory_grow(0, extra);
        if (prev < 0) return NULL;
        uintptr_t base = (uintptr_t)prev << 16;
        if (base == g_brk_end) {
            g_brk_end += (extra << 16);
        } else {
            g_brk = base;
            g_brk_end = base + (extra << 16);
            if (need > (size_t)(g_brk_end - g_brk)) {
                size_t more = ((need - (size_t)(g_brk_end - g_brk)) + 65535u) >> 16;
                long prev2 = __builtin_wasm_memory_grow(0, more);
                if (prev2 < 0) return NULL;
                g_brk_end += (more << 16);
            }
        }
    }
    void *p = (void *)g_brk;
    g_brk += need;
    return p;
}

void *malloc(size_t size) {
    if (!size) size = 16;
    if (size > ((size_t)-1) - sizeof(Block) - 16u) { errno = ENOMEM; return NULL; }
    size_t cap = 0;
    unsigned bidx = vmia_size_to_bucket(size, &cap);
    if (bidx + 1 < VMIA_ALLOC_BUCKETS) {
        Block *b = g_free_buckets[bidx];
        if (b) {
            g_free_buckets[bidx] = b->next;
            b->next = NULL;
            b->magic = VMIA_BLOCK_LIVE_MAGIC;
            return (void *)(b + 1);
        }
    } else {
        // Large allocations (> largest power-of-two bucket): first-fit in overflow bucket
        Block **pp = &g_free_buckets[VMIA_ALLOC_BUCKETS - 1];
        while (*pp) {
            if ((*pp)->size >= cap) {
                Block *b = *pp;
                *pp = b->next;
                b->next = NULL;
                b->magic = VMIA_BLOCK_LIVE_MAGIC;
                return (void *)(b + 1);
            }
            pp = &(*pp)->next;
        }
    }
    Block *b = (Block *)sbrk_wasm(sizeof(Block) + cap);
    if (!b) { errno = ENOMEM; return NULL; }
    b->size = cap;
    b->magic = VMIA_BLOCK_LIVE_MAGIC;
    b->next = NULL;
    b->_pad = bidx;
    return (void *)(b + 1);
}

void *calloc(size_t nmemb, size_t size) {
    if (nmemb && size > ((size_t)-1) / nmemb) {
        errno = ENOMEM;
        return NULL;
    }
    size_t total = nmemb * size;
    void *p = malloc(total);
    if (p) memset(p, 0, total);
    return p;
}

static Block *vmia_unwrap_block(void *ptr, size_t *usable_size) {
    Block *b = ((Block *)ptr) - 1;
    if (b->magic == VMIA_BLOCK_ALIGN_MAGIC) {
        if (usable_size) *usable_size = b->size;
        return b->next;
    }
    if (usable_size) *usable_size = b->size;
    return b;
}

void free(void *ptr) {
    if (!ptr) return;
    Block *b = vmia_unwrap_block(ptr, NULL);
    if (!b || b->magic != VMIA_BLOCK_LIVE_MAGIC) return;
    b->magic = VMIA_BLOCK_FREE_MAGIC;
    unsigned bidx = (unsigned)b->_pad;
    if (bidx >= VMIA_ALLOC_BUCKETS) bidx = VMIA_ALLOC_BUCKETS - 1;
    b->next = g_free_buckets[bidx];
    g_free_buckets[bidx] = b;
}

void *realloc(void *ptr, size_t size) {
    if (!ptr) return malloc(size);
    if (!size) { free(ptr); return NULL; }
    size_t old_size = 0;
    Block *real = vmia_unwrap_block(ptr, &old_size);
    if (!real) return NULL;
    if (old_size >= size) return ptr;
    void *n = malloc(size);
    if (!n) return NULL;
    memcpy(n, ptr, old_size);
    free(ptr);
    return n;
}

void *aligned_alloc(size_t alignment, size_t size) {
    if (alignment <= 16) return malloc(size);
    if ((alignment & (alignment - 1)) != 0) { errno = EINVAL; return NULL; }
    if (size > ((size_t)-1) - alignment - sizeof(Block)) { errno = ENOMEM; return NULL; }
    void *raw = malloc(size + alignment + sizeof(Block));
    if (!raw) return NULL;
    Block *real = ((Block *)raw) - 1;
    uintptr_t start = (uintptr_t)raw + sizeof(Block);
    uintptr_t aligned = (start + (alignment - 1)) & ~(uintptr_t)(alignment - 1);
    Block *hdr = ((Block *)aligned) - 1;
    hdr->size = size;
    hdr->magic = VMIA_BLOCK_ALIGN_MAGIC;
    hdr->next = real;
    hdr->_pad = 0;
    return (void *)aligned;
}

int posix_memalign(void **memptr, size_t alignment, size_t size) {
    if (!memptr || alignment < sizeof(void *) || (alignment & (alignment - 1)) != 0) {
        return EINVAL;
    }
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
// In-place non-recursive heapsort: guaranteed O(n log n) worst-case, O(1) stack.
static void sift_down(unsigned char *arr, size_t start, size_t end, size_t size,
                      int (*compar)(const void *, const void *)) {
    size_t root = start;
    while (2 * root + 1 <= end) {
        size_t child = 2 * root + 1;
        size_t sw = root;
        if (compar(arr + sw * size, arr + child * size) < 0) sw = child;
        if (child + 1 <= end && compar(arr + sw * size, arr + (child + 1) * size) < 0) sw = child + 1;
        if (sw == root) return;
        swap_bytes(arr + root * size, arr + sw * size, size);
        root = sw;
    }
}
void qsort(void *base, size_t nmemb, size_t size, int (*compar)(const void *, const void *)) {
    if (nmemb < 2 || size == 0) return;
    unsigned char *arr = (unsigned char *)base;
    for (size_t start = nmemb / 2; start > 0; --start) {
        sift_down(arr, start - 1, nmemb - 1, size, compar);
    }
    for (size_t end = nmemb - 1; end > 0; --end) {
        swap_bytes(arr, arr + end * size, size);
        sift_down(arr, 0, end - 1, size, compar);
    }
}

// ---- POSIX syscalls over vmia.syscall -----------------------------------------------------------
int openat(int dirfd, const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, unsigned); va_end(ap);
    }
    return (int)sys_ret(vmia_syscall_noblock(NR_OPENAT, dirfd, (int64_t)(uintptr_t)path, flags, mode, 0, 0));
}
int open(const char *path, int flags, ...) {
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap; va_start(ap, flags); mode = (mode_t)va_arg(ap, unsigned); va_end(ap);
    }
    return (int)sys_ret(vmia_syscall_noblock(NR_OPENAT, AT_FDCWD, (int64_t)(uintptr_t)path, flags, mode, 0, 0));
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
    return (int)sys_ret(vmia_syscall_noblock(NR_FTRUNCATE, fd, length, 0, 0, 0, 0));
}
int fcntl(int fd, int cmd, ...) {
    int64_t arg = 0;
    if (cmd != F_GETFD && cmd != F_GETFL && cmd != 9 /* F_GETOWN */) {
        va_list ap;
        va_start(ap, cmd);
        arg = va_arg(ap, intptr_t);
        va_end(ap);
    }
    return (int)sys_ret(vmia_syscall_noblock(NR_FCNTL, fd, cmd, arg, 0, 0, 0));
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
    size_t got = 0;
    while (got < length) {
        ssize_t n = pread(fd, (unsigned char *)buf + got, length - got, offset + (off_t)got);
        if (n < 0) {
            int saved = errno;
            free(buf);
            errno = saved;
            return MAP_FAILED;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    if (got < length) memset((unsigned char *)buf + got, 0, length - got);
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

typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} vmia_linux_timespec64_t;

int poll(struct pollfd *fds, nfds_t nfds, int timeout) {
    vmia_linux_timespec64_t ts = {0, 0};
    vmia_linux_timespec64_t *tsp = NULL;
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
static uint64_t g_env_owned[4]; // bitmask of g_env_ptrs slots allocated by setenv()

static void vmia_env_set_owned(size_t idx, int owned) {
    if (idx >= 256) return;
    if (owned) g_env_owned[idx >> 6] |= (1ULL << (idx & 63));
    else g_env_owned[idx >> 6] &= ~(1ULL << (idx & 63));
}
static int vmia_env_is_owned(size_t idx) {
    return (idx < 256) && ((g_env_owned[idx >> 6] & (1ULL << (idx & 63))) != 0);
}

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
            if (__environ == g_env_ptrs && vmia_env_is_owned(i)) free(__environ[i]);
            __environ[i] = entry;
            if (__environ == g_env_ptrs) vmia_env_set_owned(i, 1);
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
    if (__environ == g_env_ptrs) { vmia_env_set_owned(i, 1); vmia_env_set_owned(i + 1, 0); }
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
            if (__environ == g_env_ptrs && vmia_env_is_owned(i)) free(__environ[i]);
            __environ[i] = string;
            if (__environ == g_env_ptrs) vmia_env_set_owned(i, 0);
            return 0;
        }
    }
    if (i + 1 >= 256) { errno = ENOMEM; return -1; }
    __environ[i] = string;
    __environ[i + 1] = NULL;
    if (__environ == g_env_ptrs) { vmia_env_set_owned(i, 0); vmia_env_set_owned(i + 1, 0); }
    return 0;
}
int unsetenv(const char *name) {
    if (!name || !*name || strchr(name, '=')) { errno = EINVAL; return -1; }
    if (!__environ) return 0;
    size_t len = strlen(name);
    for (size_t i = 0; __environ[i]; ++i) {
        if (strncmp(__environ[i], name, len) == 0 && __environ[i][len] == '=') {
            if (__environ == g_env_ptrs && vmia_env_is_owned(i)) free(__environ[i]);
            while (__environ[i]) {
                __environ[i] = __environ[i + 1];
                if (__environ == g_env_ptrs) vmia_env_set_owned(i, vmia_env_is_owned(i + 1));
                ++i;
            }
            break;
        }
    }
    return 0;
}
int close(int fd) { return (int)sys_ret(vmia_syscall_noblock(NR_CLOSE, fd, 0, 0, 0, 0, 0)); }
off_t lseek(int fd, off_t offset, int whence) {
    return (off_t)sys_ret(vmia_syscall_noblock(NR_LSEEK, fd, offset, whence, 0, 0, 0));
}
int dup(int oldfd) { return (int)sys_ret(vmia_syscall_noblock(NR_DUP, oldfd, 0, 0, 0, 0, 0)); }
int dup2(int oldfd, int newfd) {
    if (oldfd == newfd) {
        if (fcntl(oldfd, F_GETFL) < 0) { errno = EBADF; return -1; }
        return newfd;
    }
    return (int)sys_ret(vmia_syscall_noblock(NR_DUP3, oldfd, newfd, 0, 0, 0, 0));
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
    int r = (int)sys_ret(vmia_syscall_noblock(NR_NEWFSTATAT, AT_FDCWD, (int64_t)(uintptr_t)path, (int64_t)(uintptr_t)&kst, 0, 0, 0));
    if (r == 0 && st) vmia_copy_stat(st, &kst);
    return r;
}
int lstat(const char *path, struct stat *st) {
    vmia_linux_stat64_t kst;
    int r = (int)sys_ret(vmia_syscall_noblock(NR_NEWFSTATAT, AT_FDCWD, (int64_t)(uintptr_t)path, (int64_t)(uintptr_t)&kst, AT_SYMLINK_NOFOLLOW, 0, 0));
    if (r == 0 && st) vmia_copy_stat(st, &kst);
    return r;
}
int fstat(int fd, struct stat *st) {
    vmia_linux_stat64_t kst;
    int r = (int)sys_ret(vmia_syscall_noblock(NR_FSTAT, fd, (int64_t)(uintptr_t)&kst, 0, 0, 0, 0));
    if (r == 0 && st) vmia_copy_stat(st, &kst);
    return r;
}
int mkdir(const char *path, mode_t mode) {
    return (int)sys_ret(vmia_syscall_noblock(NR_MKDIRAT, AT_FDCWD, (int64_t)(uintptr_t)path, mode, 0, 0, 0));
}
int chmod(const char *path, mode_t mode) {
    return (int)sys_ret(vmia_syscall_noblock(NR_FCHMODAT, AT_FDCWD, (int64_t)(uintptr_t)path, mode, 0, 0, 0));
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
        if (errno != EEXIST) return NULL;
    }
    errno = EEXIST;
    return NULL;
}
int rmdir(const char *path) {
    return (int)sys_ret(vmia_syscall_noblock(NR_UNLINKAT, AT_FDCWD, (int64_t)(uintptr_t)path, AT_REMOVEDIR, 0, 0, 0));
}
int unlink(const char *path) {
    return (int)sys_ret(vmia_syscall_noblock(NR_UNLINKAT, AT_FDCWD, (int64_t)(uintptr_t)path, 0, 0, 0, 0));
}
int rename(const char *oldpath, const char *newpath) {
    return (int)sys_ret(vmia_syscall_noblock(NR_RENAMEAT, AT_FDCWD, (int64_t)(uintptr_t)oldpath,
                                     AT_FDCWD, (int64_t)(uintptr_t)newpath, 0, 0));
}
int remove(const char *path) {
    int r = unlink(path);
    return r < 0 ? rmdir(path) : r;
}
int chdir(const char *path) { return (int)sys_ret(vmia_syscall(NR_CHDIR, (int64_t)(uintptr_t)path, 0, 0, 0, 0, 0)); }
char *getcwd(char *buf, size_t size) {
    int64_t r = sys_ret(vmia_syscall_noblock(NR_GETCWD, (int64_t)(uintptr_t)buf, (int64_t)size, 0, 0, 0, 0));
    return r < 0 ? NULL : buf;
}
int access(const char *path, int mode) {
    return (int)sys_ret(vmia_syscall_noblock(NR_FACCESSAT, AT_FDCWD, (int64_t)(uintptr_t)path, mode, 0, 0, 0));
}
pid_t getpid(void) { return (pid_t)vmia_syscall_noblock(NR_GETPID, 0, 0, 0, 0, 0, 0); }
pid_t fork(void) { return (pid_t)sys_ret(vmia_syscall(NR_CLONE, SIGCHLD, 0, 0, 0, 0, 0)); }
int pipe(int fds[2]) { return (int)sys_ret(vmia_syscall(NR_PIPE2, (int64_t)(uintptr_t)fds, 0, 0, 0, 0, 0)); }
pid_t waitpid(pid_t pid, int *status, int options) {
    return (pid_t)sys_ret(vmia_syscall(NR_WAIT4, pid, (int64_t)(uintptr_t)status, options, 0, 0, 0));
}
int uname(struct utsname *buf) { return (int)sys_ret(vmia_syscall_noblock(NR_UNAME, (int64_t)(uintptr_t)buf, 0, 0, 0, 0, 0)); }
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
    vmia_linux_timespec64_t kts = {0, 0};
    int r = (int)sys_ret(vmia_syscall_noblock(NR_CLOCK_GETTIME, linux_clk, (int64_t)(uintptr_t)&kts, 0, 0, 0, 0));
    if (r == 0 && tp) {
        tp->tv_sec = kts.tv_sec;
        tp->tv_nsec = (long)kts.tv_nsec;
    }
    return r;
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
    if (!req) { errno = EFAULT; return -1; }
    vmia_linux_timespec64_t kreq = { req->tv_sec, (int64_t)req->tv_nsec };
    vmia_linux_timespec64_t krem = { 0, 0 };
    int r = (int)sys_ret(vmia_syscall(NR_NANOSLEEP, (int64_t)(uintptr_t)&kreq,
                                      rem ? (int64_t)(uintptr_t)&krem : 0, 0, 0, 0, 0));
    if (r < 0 && errno == EINTR && rem) {
        rem->tv_sec = krem.tv_sec;
        rem->tv_nsec = (long)krem.tv_nsec;
    }
    return r;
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
static uint64_t g_tls_used[2];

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
    if (!key) return EINVAL;
    for (unsigned int k = 0; k < 128; ++k) {
        if ((g_tls_used[k >> 6] & (1ULL << (k & 63))) == 0) {
            g_tls_used[k >> 6] |= (1ULL << (k & 63));
            g_tls_vals[k] = NULL;
            *key = k;
            return 0;
        }
    }
    return EAGAIN;
}
int pthread_key_delete(unsigned int key) {
    if (key >= 128) return EINVAL;
    g_tls_used[key >> 6] &= ~(1ULL << (key & 63));
    g_tls_vals[key] = NULL;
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
    int fd = open(path, O_RDONLY | O_DIRECTORY | O_CLOEXEC, 0);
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
static void (*g_atexit_fns[32])(void);
static size_t g_atexit_count = 0;
int atexit(void (*func)(void)) {
    if (!func || g_atexit_count >= 32) return -1;
    g_atexit_fns[g_atexit_count++] = func;
    return 0;
}
void exit(int status) {
    while (g_atexit_count > 0) {
        void (*fn)(void) = g_atexit_fns[--g_atexit_count];
        if (fn) fn();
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
    pid_t popen_pid;
};

static struct _VMIA_FILE g_stdin  = {0, 0, 0, -1, 0};
static struct _VMIA_FILE g_stdout = {1, 0, 0, -1, 0};
static struct _VMIA_FILE g_stderr = {2, 0, 0, -1, 0};
FILE *stdin  = &g_stdin;
FILE *stdout = &g_stdout;
FILE *stderr = &g_stderr;

int fileno(FILE *fp) { return fp ? fp->fd : -1; }
int feof(FILE *fp) { return fp ? fp->eof : 0; }
int ferror(FILE *fp) { return fp ? fp->err : 0; }
int fflush(FILE *fp) { (void)fp; return 0; }

static int vmia_parse_fopen_mode(const char *mode, int *out_flags) {
    if (!mode || !mode[0]) { errno = EINVAL; return -1; }
    int flags = 0;
    if (mode[0] == 'r') flags = strchr(mode, '+') ? O_RDWR : O_RDONLY;
    else if (mode[0] == 'w') flags = (strchr(mode, '+') ? O_RDWR : O_WRONLY) | O_CREAT | O_TRUNC;
    else if (mode[0] == 'a') flags = (strchr(mode, '+') ? O_RDWR : O_WRONLY) | O_CREAT | O_APPEND;
    else { errno = EINVAL; return -1; }
    *out_flags = flags;
    return 0;
}

FILE *fopen(const char *path, const char *mode) {
    if (!path) { errno = EINVAL; return NULL; }
    int flags = 0;
    if (vmia_parse_fopen_mode(mode, &flags) != 0) return NULL;
    int fd = open(path, flags, 0644);
    if (fd < 0) return NULL;
    FILE *fp = (FILE *)malloc(sizeof(FILE));
    if (!fp) { close(fd); return NULL; }
    fp->fd = fd; fp->eof = 0; fp->err = 0; fp->unget_c = -1; fp->popen_pid = 0;
    return fp;
}

FILE *fdopen(int fd, const char *mode) {
    (void)mode;
    if (fd < 0) { errno = EBADF; return NULL; }
    FILE *fp = (FILE *)malloc(sizeof(FILE));
    if (!fp) { errno = ENOMEM; return NULL; }
    fp->fd = fd; fp->eof = 0; fp->err = 0; fp->unget_c = -1; fp->popen_pid = 0;
    return fp;
}

FILE *freopen(const char *path, const char *mode, FILE *stream) {
    if (!stream) return fopen(path, mode);
    if (!path) { errno = EINVAL; return NULL; }
    int flags = 0;
    if (vmia_parse_fopen_mode(mode, &flags) != 0) return NULL;
    close(stream->fd);
    int fd = open(path, flags, 0644);
    if (fd < 0) { stream->fd = -1; return NULL; }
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
    if (nmemb > ((size_t)-1) / size) { fp->err = 1; errno = EOVERFLOW; return 0; }
    size_t want = size * nmemb, got = 0;
    unsigned char *dst = (unsigned char *)ptr;
    if (fp->unget_c >= 0 && got < want) {
        dst[got++] = (unsigned char)fp->unget_c;
        fp->unget_c = -1;
    }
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
    if (nmemb > ((size_t)-1) / size) { fp->err = 1; errno = EOVERFLOW; return 0; }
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
    return fseeko(fp, (off_t)offset, whence);
}
int fseeko(FILE *fp, off_t offset, int whence) {
    if (!fp) { errno = EINVAL; return -1; }
    if (whence == SEEK_CUR && fp->unget_c >= 0) offset -= 1;
    if (lseek(fp->fd, offset, whence) < 0) return -1;
    fp->eof = 0;
    fp->unget_c = -1;
    return 0;
}
long ftell(FILE *fp) {
    if (!fp) return -1L;
    off_t p = lseek(fp->fd, 0, SEEK_CUR);
    if (p < 0) return -1L;
    if (fp->unget_c >= 0 && p > 0) p -= 1;
    return (long)p;
}
off_t ftello(FILE *fp) {
    if (!fp) return (off_t)-1;
    off_t p = lseek(fp->fd, 0, SEEK_CUR);
    if (p < 0) return (off_t)-1;
    if (fp->unget_c >= 0 && p > 0) p -= 1;
    return p;
}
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
        int left_align = 0, zero_pad = 0, plus_sign = 0, space_sign = 0, alt_form = 0;
        for (;;) {
            if (*p == '-') { left_align = 1; ++p; }
            else if (*p == '0') { zero_pad = 1; ++p; }
            else if (*p == '+') { plus_sign = 1; ++p; }
            else if (*p == ' ') { space_sign = 1; ++p; }
            else if (*p == '#') { alt_form = 1; ++p; }
            else break;
        }
        if (left_align) zero_pad = 0;
        int width = 0, prec = -1;
        if (*p == '*') {
            width = va_arg(ap, int);
            if (width < 0) { left_align = 1; zero_pad = 0; width = -width; }
            ++p;
        } else {
            while (isdigit((unsigned char)*p)) { width = width * 10 + (*p - '0'); ++p; }
        }
        if (*p == '.') {
            ++p;
            if (*p == '*') {
                prec = va_arg(ap, int);
                if (prec < 0) prec = -1;
                ++p;
            } else {
                prec = 0;
                while (isdigit((unsigned char)*p)) { prec = prec * 10 + (*p - '0'); ++p; }
            }
        }
        int lmod = 0;
        if (*p == 'l') { ++p; lmod = 1; if (*p == 'l') { ++p; lmod = 2; } }
        else if (*p == 'h') { ++p; lmod = -1; if (*p == 'h') { ++p; lmod = -2; } }
        else if (*p == 'z' || *p == 't') { ++p; lmod = 0; }
        else if (*p == 'j') { ++p; lmod = 2; }
        char spec = *p;
        if (!spec) break;
        if (spec == '%') { fmt_emit(buf, size, &pos, '%'); continue; }
        if (spec == 'c') {
            char ch = (char)va_arg(ap, int);
            if (!left_align) for (int pad = width - 1; pad > 0; --pad) fmt_emit(buf, size, &pos, ' ');
            fmt_emit(buf, size, &pos, ch);
            if (left_align) for (int pad = width - 1; pad > 0; --pad) fmt_emit(buf, size, &pos, ' ');
            continue;
        }
        if (spec == 's') {
            const char *s = va_arg(ap, const char *);
            if (!s) s = "(null)";
            size_t len = (prec >= 0) ? strnlen(s, (size_t)prec) : strlen(s);
            if (!left_align) for (int pad = width - (int)len; pad > 0; --pad) fmt_emit(buf, size, &pos, ' ');
            for (size_t i = 0; i < len; ++i) fmt_emit(buf, size, &pos, s[i]);
            if (left_align) for (int pad = width - (int)len; pad > 0; --pad) fmt_emit(buf, size, &pos, ' ');
            continue;
        }
        if (spec == 'f' || spec == 'F' || spec == 'g' || spec == 'G' || spec == 'e' || spec == 'E') {
            double dv = va_arg(ap, double);
            if (__builtin_isnan(dv)) {
                const char *ns = (spec == 'F' || spec == 'G' || spec == 'E') ? "NAN" : "nan";
                for (int i = 0; ns[i]; ++i) fmt_emit(buf, size, &pos, ns[i]);
                continue;
            }
            int neg_f = __builtin_signbit(dv) ? 1 : 0;
            if (neg_f) dv = -dv;
            if (__builtin_isinf(dv)) {
                if (neg_f) fmt_emit(buf, size, &pos, '-');
                else if (plus_sign) fmt_emit(buf, size, &pos, '+');
                const char *is = (spec == 'F' || spec == 'G' || spec == 'E') ? "INF" : "inf";
                for (int i = 0; is[i]; ++i) fmt_emit(buf, size, &pos, is[i]);
                continue;
            }
            if (neg_f) fmt_emit(buf, size, &pos, '-');
            else if (plus_sign) fmt_emit(buf, size, &pos, '+');
            else if (space_sign) fmt_emit(buf, size, &pos, ' ');
            int p_digits = prec >= 0 ? prec : 6;
            if (p_digits > 18) p_digits = 18;
            // Guard against i64.trunc_f64_u trap for very large magnitudes (>= 1e18)
            int exp10 = 0;
            int use_sci = (spec == 'e' || spec == 'E') || (dv >= 1e18) ||
                          ((spec == 'g' || spec == 'G') && dv > 0.0 && (dv < 1e-4 || dv >= 1e6));
            if (use_sci && dv > 0.0) {
                while (dv >= 10.0) { dv /= 10.0; ++exp10; }
                while (dv < 1.0) { dv *= 10.0; --exp10; }
            }
            double rhalf = 0.5;
            for (int i = 0; i < p_digits; ++i) rhalf *= 0.1;
            dv += rhalf;
            if (use_sci && dv >= 10.0) { dv /= 10.0; ++exp10; }
            uint64_t ip = (uint64_t)dv;
            double frac = dv - (double)ip;
            char tmp[32]; int ti = 0;
            if (!ip) tmp[ti++] = '0';
            else while (ip) { tmp[ti++] = (char)('0' + ip % 10); ip /= 10; }
            for (int i = ti - 1; i >= 0; --i) fmt_emit(buf, size, &pos, tmp[i]);
            if (p_digits > 0) {
                char fbuf[24];
                int flen = p_digits;
                for (int i = 0; i < p_digits; ++i) {
                    frac *= 10.0;
                    int d = (int)frac;
                    if (d < 0) d = 0;
                    if (d > 9) d = 9;
                    fbuf[i] = (char)('0' + d);
                    frac -= (double)d;
                }
                if ((spec == 'g' || spec == 'G') && !alt_form) {
                    while (flen > 0 && fbuf[flen - 1] == '0') --flen;
                }
                if (flen > 0) {
                    fmt_emit(buf, size, &pos, '.');
                    for (int i = 0; i < flen; ++i) fmt_emit(buf, size, &pos, fbuf[i]);
                }
            }
            if (use_sci) {
                fmt_emit(buf, size, &pos, (spec == 'E' || spec == 'G') ? 'E' : 'e');
                fmt_emit(buf, size, &pos, exp10 < 0 ? '-' : '+');
                int ae = exp10 < 0 ? -exp10 : exp10;
                if (ae < 10) fmt_emit(buf, size, &pos, '0');
                char ebuf[16]; int ei = 0;
                if (!ae) ebuf[ei++] = '0';
                else while (ae) { ebuf[ei++] = (char)('0' + ae % 10); ae /= 10; }
                for (int i = ei - 1; i >= 0; --i) fmt_emit(buf, size, &pos, ebuf[i]);
            }
            continue;
        }
        int base = (spec == 'x' || spec == 'X' || spec == 'p') ? 16 : (spec == 'o' ? 8 : 10);
        int is_signed = (spec == 'd' || spec == 'i');
        uint64_t uv = 0;
        int neg = 0;
        if (spec == 'p') {
            uv = (uint64_t)(uintptr_t)va_arg(ap, void *);
        } else if (is_signed) {
            int64_t sv = (lmod == 2) ? va_arg(ap, long long)
                       : (lmod == 1) ? (int64_t)va_arg(ap, long)
                       : (lmod == -1) ? (int64_t)(short)va_arg(ap, int)
                       : (lmod == -2) ? (int64_t)(signed char)va_arg(ap, int)
                       : (int64_t)va_arg(ap, int);
            if (sv < 0) { neg = 1; uv = (uint64_t)(-(sv + 1)) + 1ULL; }
            else uv = (uint64_t)sv;
        } else {
            uv = (lmod == 2) ? va_arg(ap, unsigned long long)
               : (lmod == 1) ? (uint64_t)va_arg(ap, unsigned long)
               : (lmod == -1) ? (uint64_t)(unsigned short)va_arg(ap, unsigned)
               : (lmod == -2) ? (uint64_t)(unsigned char)va_arg(ap, unsigned)
               : (uint64_t)va_arg(ap, unsigned);
        }
        if (prec >= 0) zero_pad = 0;
        const char *digits = (spec == 'X') ? "0123456789ABCDEF" : "0123456789abcdef";
        int is_nonzero = (uv != 0);
        char tmp[32]; int ti = 0;
        if (!uv) {
            if (prec != 0 || (alt_form && spec == 'o')) tmp[ti++] = '0';
        } else {
            while (uv) { tmp[ti++] = digits[uv % (unsigned)base]; uv /= (unsigned)base; }
        }
        int sign_ch = neg ? '-' : (is_signed && plus_sign ? '+' : (is_signed && space_sign ? ' ' : 0));
        int prefix_len = (spec == 'p') ? 2
                       : (alt_form && is_nonzero && (spec == 'x' || spec == 'X') ? 2
                       : (alt_form && is_nonzero && spec == 'o' ? 1 : 0));
        int prec_zeros = (prec > ti) ? (prec - ti) : 0;
        if (prefix_len == 1 && prec_zeros > 0) prefix_len = 0;
        int total = ti + prec_zeros + (sign_ch ? 1 : 0) + prefix_len;
        if (!left_align && !zero_pad) for (int pad = width - total; pad > 0; --pad) fmt_emit(buf, size, &pos, ' ');
        if (sign_ch) fmt_emit(buf, size, &pos, (char)sign_ch);
        if (prefix_len == 2) { fmt_emit(buf, size, &pos, '0'); fmt_emit(buf, size, &pos, spec == 'X' ? 'X' : 'x'); }
        else if (prefix_len == 1) fmt_emit(buf, size, &pos, '0');
        if (!left_align && zero_pad) for (int pad = width - total; pad > 0; --pad) fmt_emit(buf, size, &pos, '0');
        for (int z = 0; z < prec_zeros; ++z) fmt_emit(buf, size, &pos, '0');
        for (int i = ti - 1; i >= 0; --i) fmt_emit(buf, size, &pos, tmp[i]);
        if (left_align) for (int pad = width - total; pad > 0; --pad) fmt_emit(buf, size, &pos, ' ');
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
    va_list ap2;
    va_copy(ap2, ap);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap2);
    va_end(ap2);
    if (n <= 0) return n;
    if (n < (int)sizeof(tmp)) {
        fwrite(tmp, 1, (size_t)n, fp);
        return n;
    }
    char *big = (char *)malloc((size_t)n + 1);
    if (!big) {
        fwrite(tmp, 1, sizeof(tmp) - 1, fp);
        return (int)(sizeof(tmp) - 1);
    }
    vsnprintf(big, (size_t)n + 1, fmt, ap);
    fwrite(big, 1, (size_t)n, fp);
    free(big);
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
        int fd = open(tmpl, O_RDWR | O_CREAT | O_EXCL, 0600);
        if (fd >= 0) return fd;
        if (errno != EEXIST) return -1;
    }
    errno = EEXIST;
    return -1;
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
    return (int)sys_ret(vmia_syscall_noblock(NR_LINKAT, AT_FDCWD, (int64_t)(uintptr_t)oldpath, AT_FDCWD, (int64_t)(uintptr_t)newpath, 0, 0));
}

int symlink(const char *target, const char *linkpath) {
    return (int)sys_ret(vmia_syscall_noblock(NR_SYMLINKAT, (int64_t)(uintptr_t)target, AT_FDCWD, (int64_t)(uintptr_t)linkpath, 0, 0, 0));
}

ssize_t readlink(const char *pathname, char *buf, size_t bufsiz) {
    return (ssize_t)sys_ret(vmia_syscall_noblock(NR_READLINKAT, AT_FDCWD, (int64_t)(uintptr_t)pathname, (int64_t)(uintptr_t)buf, (int64_t)bufsiz, 0, 0));
}

char *realpath(const char *path, char *resolved_path) {
    if (!path || path[0] == '\0') {
        errno = path ? ENOENT : EINVAL;
        return NULL;
    }
    char work[4096];
    char tmp[4096];
    char linkbuf[4096];
    size_t wlen = strlen(path);
    if (wlen >= sizeof(work)) { errno = ENAMETOOLONG; return NULL; }
    memcpy(work, path, wlen + 1);
    int symlinks = 0;

    for (;;) {
        size_t pos = 0;
        if (work[0] != '/') {
            if (!getcwd(tmp, sizeof(tmp))) return NULL;
            pos = strlen(tmp);
            if (pos == 1 && tmp[0] == '/') pos = 0;
        }
        const char *p = work;
        int restarted = 0;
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
            size_t parent_pos = pos;
            tmp[pos++] = '/';
            memcpy(tmp + pos, seg, slen);
            pos += slen;
            tmp[pos] = '\0';

            struct stat lst;
            if (lstat(tmp, &lst) != 0) return NULL;
            if (S_ISLNK(lst.st_mode)) {
                if (++symlinks > 40) { errno = ELOOP; return NULL; }
                ssize_t rl = readlink(tmp, linkbuf, sizeof(linkbuf) - 1);
                if (rl < 0) return NULL;
                linkbuf[rl] = '\0';
                size_t rem_len = strlen(p);
                char next[4096];
                size_t npos = 0;
                if (linkbuf[0] == '/') {
                    if ((size_t)rl + rem_len >= sizeof(next)) { errno = ENAMETOOLONG; return NULL; }
                    memcpy(next, linkbuf, (size_t)rl);
                    npos = (size_t)rl;
                } else {
                    if (parent_pos + 1 + (size_t)rl + rem_len >= sizeof(next)) {
                        errno = ENAMETOOLONG;
                        return NULL;
                    }
                    if (parent_pos > 0) {
                        memcpy(next, tmp, parent_pos);
                        npos = parent_pos;
                    }
                    next[npos++] = '/';
                    memcpy(next + npos, linkbuf, (size_t)rl);
                    npos += (size_t)rl;
                }
                if (rem_len > 0) {
                    memcpy(next + npos, p, rem_len);
                    npos += rem_len;
                }
                next[npos] = '\0';
                memcpy(work, next, npos + 1);
                restarted = 1;
                break;
            }
        }
        if (restarted) continue;
        if (pos == 0) tmp[pos++] = '/';
        tmp[pos] = '\0';
        struct stat st;
        if (stat(tmp, &st) != 0) return NULL;
        if (!resolved_path) {
            resolved_path = (char *)malloc(pos + 1);
            if (!resolved_path) return NULL;
        }
        memcpy(resolved_path, tmp, pos + 1);
        return resolved_path;
    }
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

static int vmia_lookup_hosts(const char *name, struct in_addr *out) {
    FILE *fp = fopen("/etc/hosts", "r");
    if (!fp) return 0;
    char line[512];
    int found = 0;
    while (fgets(line, (int)sizeof(line), fp)) {
        char *p = line;
        while (*p == ' ' || *p == '\t') ++p;
        if (!*p || *p == '#' || *p == '\n') continue;
        char *ip_start = p;
        while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != '#') ++p;
        if (!*p || *p == '#') continue;
        *p++ = '\0';
        struct in_addr a;
        if (inet_pton(AF_INET, ip_start, &a) != 1) continue;
        while (*p && *p != '#' && *p != '\n' && *p != '\r') {
            while (*p == ' ' || *p == '\t') ++p;
            if (!*p || *p == '#' || *p == '\n' || *p == '\r') break;
            char *tok = p;
            while (*p && *p != ' ' && *p != '\t' && *p != '\n' && *p != '\r' && *p != '#') ++p;
            char saved = *p;
            *p = '\0';
            if (strcasecmp(tok, name) == 0) {
                *out = a;
                found = 1;
                break;
            }
            *p = saved;
        }
        if (found) break;
    }
    fclose(fp);
    return found;
}

static int vmia_dns_query_a(const char *name, struct in_addr *out) {
    struct in_addr ns;
    ns.s_addr = 0;
    FILE *fp = fopen("/etc/resolv.conf", "r");
    if (fp) {
        char line[256];
        while (fgets(line, (int)sizeof(line), fp)) {
            char *p = line;
            while (*p == ' ' || *p == '\t') ++p;
            if (strncmp(p, "nameserver", 10) != 0) continue;
            p += 10;
            if (*p != ' ' && *p != '\t') continue;
            while (*p == ' ' || *p == '\t') ++p;
            char *end = p;
            while (*end && *end != ' ' && *end != '\t' && *end != '\n' && *end != '\r' && *end != '#') ++end;
            *end = '\0';
            if (inet_pton(AF_INET, p, &ns) == 1) break;
        }
        fclose(fp);
    }
    if (ns.s_addr == 0) return 0;

    unsigned char q[512];
    memset(q, 0, sizeof(q));
    static uint16_t g_dns_txid = 0x4242;
    uint16_t txid = ++g_dns_txid;
    q[0] = (unsigned char)(txid >> 8);
    q[1] = (unsigned char)(txid & 0xff);
    q[2] = 0x01; // RD=1
    q[5] = 0x01; // QDCOUNT=1
    size_t pos = 12;
    const char *s = name;
    while (*s) {
        const char *dot = strchr(s, '.');
        size_t llen = dot ? (size_t)(dot - s) : strlen(s);
        if (llen == 0 || llen > 63 || pos + 1 + llen + 5 >= sizeof(q)) return 0;
        q[pos++] = (unsigned char)llen;
        memcpy(q + pos, s, llen);
        pos += llen;
        if (!dot) break;
        s = dot + 1;
    }
    q[pos++] = 0;
    q[pos++] = 0; q[pos++] = 1; // QTYPE = A
    q[pos++] = 0; q[pos++] = 1; // QCLASS = IN

    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return 0;
    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    dst.sin_addr = ns;
    int ok = 0;
    if (sendto(fd, q, pos, 0, (const struct sockaddr *)&dst, sizeof(dst)) == (ssize_t)pos) {
        struct pollfd pfd = { fd, POLLIN, 0 };
        if (poll(&pfd, 1, 2000) > 0 && (pfd.revents & POLLIN)) {
            unsigned char r[512];
            ssize_t rn = recvfrom(fd, r, sizeof(r), 0, NULL, NULL);
            if (rn >= 12 && r[0] == q[0] && r[1] == q[1] && (r[2] & 0x80) != 0 && (r[3] & 0x0f) == 0) {
                unsigned qd = ((unsigned)r[4] << 8) | r[5];
                unsigned an = ((unsigned)r[6] << 8) | r[7];
                size_t rp = 12;
                for (unsigned i = 0; i < qd && rp < (size_t)rn; ++i) {
                    while (rp < (size_t)rn) {
                        unsigned char l = r[rp++];
                        if (l == 0) break;
                        if ((l & 0xc0) == 0xc0) { if (rp < (size_t)rn) rp++; break; }
                        rp += l;
                    }
                    rp += 4;
                }
                for (unsigned i = 0; i < an && rp + 10 <= (size_t)rn; ++i) {
                    while (rp < (size_t)rn) {
                        unsigned char l = r[rp++];
                        if (l == 0) break;
                        if ((l & 0xc0) == 0xc0) { if (rp < (size_t)rn) rp++; break; }
                        rp += l;
                    }
                    if (rp + 10 > (size_t)rn) break;
                    unsigned rtype = ((unsigned)r[rp] << 8) | r[rp + 1];
                    unsigned rclass = ((unsigned)r[rp + 2] << 8) | r[rp + 3];
                    unsigned rdlen = ((unsigned)r[rp + 8] << 8) | r[rp + 9];
                    rp += 10;
                    if (rp + rdlen > (size_t)rn) break;
                    if (rtype == 1 && rclass == 1 && rdlen == 4) {
                        memcpy(&out->s_addr, r + rp, 4);
                        ok = 1;
                        break;
                    }
                    rp += rdlen;
                }
            }
        }
    }
    close(fd);
    return ok;
}

static int vmia_parse_service_port(const char *service, unsigned *out_port) {
    if (!service || !*service) { *out_port = 0; return 0; }
    if (isdigit((unsigned char)service[0])) {
        unsigned long v = 0;
        for (const char *p = service; *p; ++p) {
            if (!isdigit((unsigned char)*p)) return -1;
            v = v * 10ul + (unsigned long)(*p - '0');
            if (v > 65535ul) return -1;
        }
        *out_port = (unsigned)v;
        return 0;
    }
    if (strcasecmp(service, "http") == 0) { *out_port = 80; return 0; }
    if (strcasecmp(service, "https") == 0) { *out_port = 443; return 0; }
    if (strcasecmp(service, "domain") == 0 || strcasecmp(service, "dns") == 0) { *out_port = 53; return 0; }
    if (strcasecmp(service, "ssh") == 0) { *out_port = 22; return 0; }
    if (strcasecmp(service, "ftp") == 0) { *out_port = 21; return 0; }
    if (strcasecmp(service, "smtp") == 0) { *out_port = 25; return 0; }
    return -1;
}

int getaddrinfo(const char *node, const char *service,
                const struct addrinfo *hints, struct addrinfo **res) {
    if (!res) return EAI_FAIL;
    *res = NULL;
    if (hints && hints->ai_family != AF_UNSPEC && hints->ai_family != AF_INET) {
        return EAI_FAMILY;
    }
    unsigned port = 0;
    if (vmia_parse_service_port(service, &port) != 0) return EAI_NONAME;
    struct in_addr a;
    if (!node) {
        a.s_addr = (hints && (hints->ai_flags & AI_PASSIVE))
            ? htonl(INADDR_ANY)
            : htonl(INADDR_LOOPBACK);
    } else if (strcasecmp(node, "localhost") == 0) {
        a.s_addr = htonl(INADDR_LOOPBACK);
    } else if (inet_pton(AF_INET, node, &a) == 1) {
        /* numeric IPv4 */
    } else if (hints && (hints->ai_flags & AI_NUMERICHOST)) {
        return EAI_NONAME;
    } else if (!vmia_lookup_hosts(node, &a) && !vmia_dns_query_a(node, &a)) {
        return EAI_NONAME;
    }
    struct addrinfo *ai = (struct addrinfo *)calloc(1, sizeof(*ai));
    struct sockaddr_in *sa = (struct sockaddr_in *)calloc(1, sizeof(*sa));
    if (!ai || !sa) { free(ai); free(sa); return EAI_MEMORY; }
    sa->sin_family = AF_INET;
    sa->sin_port = htons((uint16_t)port);
    sa->sin_addr = a;
    ai->ai_family = AF_INET;
    ai->ai_socktype = (hints && hints->ai_socktype) ? hints->ai_socktype : SOCK_STREAM;
    ai->ai_protocol = (hints && hints->ai_protocol) ? hints->ai_protocol
                    : (ai->ai_socktype == SOCK_DGRAM ? IPPROTO_UDP : IPPROTO_TCP);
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
// Iterative two-pointer glob matcher: worst-case O(n*m), zero recursion stack risk.
static int fnmatch_impl(const char *p, const char *s, int flags) {
    int nocase = (flags & FNM_CASEFOLD) != 0;
    int path = (flags & FNM_PATHNAME) != 0;
    int noesc = (flags & FNM_NOESCAPE) != 0;
    const char *star_p = NULL;
    const char *star_s = NULL;
    while (*s) {
        if (*p == '*') {
            while (*p == '*') ++p;
            star_p = p;
            star_s = s;
            continue;
        }
        if (*p == '?') {
            if (!path || *s != '/') { ++p; ++s; continue; }
        } else if (*p == '[') {
            if (!path || *s != '/') {
                const char *q = p + 1;
                int neg = (*q == '!' || *q == '^');
                if (neg) ++q;
                int matched = 0;
                unsigned char sc = (unsigned char)(nocase ? tolower((unsigned char)*s) : *s);
                while (*q && *q != ']') {
                    unsigned char c1 = (unsigned char)(nocase ? tolower((unsigned char)*q) : *q);
                    ++q;
                    if (*q == '-' && q[1] && q[1] != ']') {
                        ++q;
                        unsigned char c2 = (unsigned char)(nocase ? tolower((unsigned char)*q) : *q);
                        ++q;
                        if (sc >= c1 && sc <= c2) matched = 1;
                    } else if (sc == c1) {
                        matched = 1;
                    }
                }
                if (*q == ']') {
                    ++q;
                    if (matched != neg) { p = q; ++s; continue; }
                }
            }
        } else if (*p) {
            const char *next_p = p;
            char c = *next_p++;
            if (c == '\\' && !noesc && *next_p) c = *next_p++;
            unsigned char pc = (unsigned char)(nocase ? tolower((unsigned char)c) : c);
            unsigned char sc = (unsigned char)(nocase ? tolower((unsigned char)*s) : *s);
            if (pc == sc) { p = next_p; ++s; continue; }
        }
        if (star_p && (!path || *star_s != '/')) {
            p = star_p;
            s = ++star_s;
            continue;
        }
        return FNM_NOMATCH;
    }
    while (*p == '*') ++p;
    return *p == '\0' ? 0 : FNM_NOMATCH;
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
    int ms = -1;
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_usec < 0) { errno = EINVAL; return -1; }
        long long total = (long long)timeout->tv_sec * 1000LL + (long long)(timeout->tv_usec / 1000);
        if (total == 0 && timeout->tv_usec > 0) total = 1;
        ms = total > 0x7fffffffLL ? 0x7fffffff : (int)total;
    }
    struct pollfd stack_pfds[64];
    struct pollfd *pfds = stack_pfds;
    if (nfds > 64) {
        pfds = (struct pollfd *)malloc((size_t)nfds * sizeof(struct pollfd));
        if (!pfds) { errno = ENOMEM; return -1; }
    }
    nfds_t count = 0;
    for (int fd = 0; fd < nfds; ++fd) {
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
    int r = poll(pfds, count, ms);
    if (r < 0) {
        if (pfds != stack_pfds) free(pfds);
        return -1;
    }
    if (readfds) FD_ZERO(readfds);
    if (writefds) FD_ZERO(writefds);
    if (exceptfds) FD_ZERO(exceptfds);
    int ready = 0;
    for (nfds_t i = 0; i < count; ++i) {
        if (readfds && (pfds[i].events & POLLIN) && (pfds[i].revents & (POLLIN | POLLHUP | POLLERR))) {
            FD_SET(pfds[i].fd, readfds); ++ready;
        }
        if (writefds && (pfds[i].events & POLLOUT) && (pfds[i].revents & (POLLOUT | POLLERR))) {
            FD_SET(pfds[i].fd, writefds); ++ready;
        }
        if (exceptfds && (pfds[i].events & POLLPRI) && (pfds[i].revents & POLLPRI)) {
            FD_SET(pfds[i].fd, exceptfds); ++ready;
        }
    }
    if (pfds != stack_pfds) free(pfds);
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
    int64_t r = sys_ret(vmia_syscall_noblock(NR_NEWFSTATAT, dirfd, (int64_t)(uintptr_t)path, (int64_t)(uintptr_t)kst, flags, 0, 0));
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

pid_t getppid(void) { return (pid_t)sys_ret(vmia_syscall_noblock(NR_GETPPID, 0, 0, 0, 0, 0, 0)); }
uid_t getuid(void)  { return (uid_t)sys_ret(vmia_syscall_noblock(NR_GETUID, 0, 0, 0, 0, 0, 0)); }
uid_t geteuid(void) { return (uid_t)sys_ret(vmia_syscall_noblock(NR_GETEUID, 0, 0, 0, 0, 0, 0)); }
gid_t getgid(void)  { return (gid_t)sys_ret(vmia_syscall_noblock(NR_GETGID, 0, 0, 0, 0, 0, 0)); }
gid_t getegid(void) { return (gid_t)sys_ret(vmia_syscall_noblock(NR_GETEGID, 0, 0, 0, 0, 0, 0)); }
int isatty(int fd) {
    if (fd < 0) { errno = EBADF; return 0; }
    unsigned char termios_buf[64];
    int r = ioctl(fd, TCGETS, termios_buf);
    return r == 0 ? 1 : 0;
}

int tcgetattr(int fd, struct termios *termios_p) {
    if (!termios_p) { errno = EINVAL; return -1; }
    memset(termios_p, 0, sizeof(*termios_p));
    return ioctl(fd, TCGETS, termios_p);
}
int tcsetattr(int fd, int optional_actions, const struct termios *termios_p) {
    if (!termios_p) { errno = EINVAL; return -1; }
    unsigned long req = 0;
    if (optional_actions == TCSANOW) req = TCSETS;
    else if (optional_actions == TCSADRAIN) req = TCSETSW;
    else if (optional_actions == TCSAFLUSH) req = TCSETSF;
    else { errno = EINVAL; return -1; }
    return ioctl(fd, req, (void *)termios_p);
}
void cfmakeraw(struct termios *t) {
    if (!t) return;
    t->c_iflag &= ~(tcflag_t)(IGNBRK | BRKINT | PARMRK | ISTRIP | INLCR | IGNCR | ICRNL | IXON);
    t->c_oflag &= ~(tcflag_t)OPOST;
    t->c_lflag &= ~(tcflag_t)(ECHO | ECHONL | ICANON | ISIG | IEXTEN);
    t->c_cflag &= ~(tcflag_t)(CSIZE | PARENB);
    t->c_cflag |= CS8;
    t->c_cc[VMIN] = 1;
    t->c_cc[VTIME] = 0;
}
speed_t cfgetispeed(const struct termios *t) { return t ? t->__c_ispeed : B0; }
speed_t cfgetospeed(const struct termios *t) { return t ? t->__c_ospeed : B0; }
int cfsetispeed(struct termios *t, speed_t s) { if (!t) { errno = EINVAL; return -1; } t->__c_ispeed = s; return 0; }
int cfsetospeed(struct termios *t, speed_t s) { if (!t) { errno = EINVAL; return -1; } t->__c_ospeed = s; return 0; }
int tcdrain(int fd) { return (fd < 0) ? (errno = EBADF, -1) : 0; }
int tcflush(int fd, int queue_selector) { (void)queue_selector; return (fd < 0) ? (errno = EBADF, -1) : 0; }
int tcflow(int fd, int action) { (void)action; return (fd < 0) ? (errno = EBADF, -1) : 0; }
int tcsendbreak(int fd, int duration) { (void)duration; return (fd < 0) ? (errno = EBADF, -1) : 0; }

int system(const char *command) {
    if (!command) return access("/bin/sh", X_OK) == 0 ? 1 : 0;
    pid_t pid = fork();
    if (pid < 0) return -1;
    if (pid == 0) {
        char *argv[] = { "sh", "-c", (char *)command, NULL };
        execve("/bin/sh", argv, __environ);
        _exit(127);
    }
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
}

FILE *popen(const char *command, const char *type) {
    if (!command || !type || (type[0] != 'r' && type[0] != 'w')) {
        errno = EINVAL;
        return NULL;
    }
    int is_read = (type[0] == 'r');
    int fds[2];
    if (pipe(fds) != 0) return NULL;
    pid_t pid = fork();
    if (pid < 0) {
        close(fds[0]); close(fds[1]);
        return NULL;
    }
    if (pid == 0) {
        if (is_read) {
            if (fds[1] != STDOUT_FILENO) {
                dup2(fds[1], STDOUT_FILENO);
                close(fds[1]);
            }
            if (fds[0] != STDOUT_FILENO) close(fds[0]);
        } else {
            if (fds[0] != STDIN_FILENO) {
                dup2(fds[0], STDIN_FILENO);
                close(fds[0]);
            }
            if (fds[1] != STDIN_FILENO) close(fds[1]);
        }
        char *argv[] = { "sh", "-c", (char *)command, NULL };
        execve("/bin/sh", argv, __environ);
        _exit(127);
    }
    int keep_fd = is_read ? fds[0] : fds[1];
    close(is_read ? fds[1] : fds[0]);
    (void)fcntl(keep_fd, F_SETFD, FD_CLOEXEC);
    FILE *fp = fdopen(keep_fd, is_read ? "r" : "w");
    if (!fp) {
        close(keep_fd);
        (void)waitpid(pid, NULL, 0);
        return NULL;
    }
    fp->popen_pid = pid;
    return fp;
}

int pclose(FILE *stream) {
    if (!stream || stream->popen_pid <= 0) {
        errno = EINVAL;
        return -1;
    }
    pid_t pid = stream->popen_pid;
    stream->popen_pid = 0;
    fclose(stream);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0) {
        if (errno != EINTR) return -1;
    }
    return status;
}
int execve(const char *path, char *const argv[], char *const envp[]) {
    if (!path) { errno = EFAULT; return -1; }
    size_t argc = 0;
    if (argv) while (argv[argc]) ++argc;
    size_t envc = 0;
    if (envp) while (envp[envc]) ++envc;
    uint64_t stack_argv64[64];
    uint64_t stack_envp64[64];
    uint64_t *argv64 = stack_argv64;
    uint64_t *envp64 = stack_envp64;
    if (argc + 1 > 64) {
        argv64 = (uint64_t *)malloc((argc + 1) * sizeof(uint64_t));
        if (!argv64) { errno = ENOMEM; return -1; }
    }
    if (envc + 1 > 64) {
        envp64 = (uint64_t *)malloc((envc + 1) * sizeof(uint64_t));
        if (!envp64) {
            if (argv64 != stack_argv64) free(argv64);
            errno = ENOMEM;
            return -1;
        }
    }
    for (size_t i = 0; i < argc; ++i) argv64[i] = (uint64_t)(uintptr_t)argv[i];
    argv64[argc] = 0;
    for (size_t i = 0; i < envc; ++i) envp64[i] = (uint64_t)(uintptr_t)envp[i];
    envp64[envc] = 0;
    int r = (int)sys_ret(vmia_syscall(NR_EXECVE, (int64_t)(uintptr_t)path,
                                      (int64_t)(uintptr_t)argv64,
                                      (int64_t)(uintptr_t)envp64, 0, 0, 0));
    int saved = errno;
    if (argv64 != stack_argv64) free(argv64);
    if (envp64 != stack_envp64) free(envp64);
    errno = saved;
    return r;
}
int execv(const char *path, char *const argv[]) { return execve(path, argv, __environ); }
static char *vmia_lookup_env(const char *name) {
    if (!name || !__environ) return NULL;
    size_t len = strlen(name);
    for (size_t i = 0; __environ[i]; ++i) {
        if (strncmp(__environ[i], name, len) == 0 && __environ[i][len] == '=') {
            return __environ[i] + len + 1;
        }
    }
    return NULL;
}

int execvp(const char *file, char *const argv[]) {
    if (!file || !*file) { errno = ENOENT; return -1; }
    if (strchr(file, '/')) return execve(file, argv, __environ);
    const char *path_env = vmia_lookup_env("PATH");
    if (!path_env || !*path_env) path_env = "/usr/local/bin:/usr/bin:/bin";
    size_t flen = strlen(file);
    int last_err = ENOENT;
    const char *p = path_env;
    char cand[4096];
    while (*p) {
        const char *colon = strchr(p, ':');
        size_t dlen = colon ? (size_t)(colon - p) : strlen(p);
        if (dlen == 0) {
            if (flen < sizeof(cand)) {
                memcpy(cand, file, flen + 1);
                execve(cand, argv, __environ);
                if (errno != ENOENT && errno != ENOTDIR) last_err = errno;
            }
        } else if (dlen + 1 + flen < sizeof(cand)) {
            memcpy(cand, p, dlen);
            cand[dlen] = '/';
            memcpy(cand + dlen + 1, file, flen + 1);
            execve(cand, argv, __environ);
            if (errno != ENOENT && errno != ENOTDIR) last_err = errno;
        }
        if (!colon) break;
        p = colon + 1;
    }
    errno = last_err;
    return -1;
}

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
int setvbuf(FILE *fp, char *buf, int mode, size_t size) {
    (void)fp; (void)buf; (void)mode; (void)size;
    return 0;
}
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
    return vmia_kmp_search((const unsigned char *)haystack, haystacklen,
                           (const unsigned char *)needle, needlelen);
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
    if (!mnt || !mnt->mnt_opts || !opt || !*opt) return NULL;
    size_t olen = strlen(opt);
    const char *p = mnt->mnt_opts;
    while (*p) {
        if (strncmp(p, opt, olen) == 0 && (p[olen] == '\0' || p[olen] == ',' || p[olen] == '=')) {
            return (char *)p;
        }
        while (*p && *p != ',') ++p;
        if (*p == ',') ++p;
    }
    return NULL;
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

// ---- Entry point (_start -> load /proc/self/environ -> main) ------------------------------------
char **__environ = NULL;
extern char **environ __attribute__((alias("__environ")));
static char g_env_buf[4096];

static void vmia_init_environ(void) {
    size_t count = 0;
    int fd = open("/proc/self/environ", O_RDONLY, 0);
    if (fd >= 0) {
        char *ebuf = g_env_buf;
        size_t cap = sizeof(g_env_buf);
        size_t total = 0;
        for (;;) {
            if (total + 1 >= cap) {
                size_t new_cap = cap * 2;
                char *nb = (ebuf == g_env_buf) ? (char *)malloc(new_cap) : (char *)realloc(ebuf, new_cap);
                if (!nb) break;
                if (ebuf == g_env_buf) memcpy(nb, g_env_buf, total);
                ebuf = nb;
                cap = new_cap;
            }
            ssize_t n = read(fd, ebuf + total, cap - 1 - total);
            if (n <= 0) break;
            total += (size_t)n;
        }
        close(fd);
        if (total > 0) {
            ebuf[total] = '\0';
            for (size_t i = 0; i < total && count + 1 < 256; ) {
                if (ebuf[i] != '\0') {
                    g_env_ptrs[count++] = &ebuf[i];
                    while (i < total && ebuf[i] != '\0') ++i;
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
    return vmia_lookup_env(name);
}

static char g_argv_buf[4096];
static char *g_argv_ptrs[256];

static void vmia_init_argv(int *out_argc, char ***out_argv) {
    char *abuf = g_argv_buf;
    size_t cap = sizeof(g_argv_buf);
    size_t total = 0;
    int fd = open("/proc/self/cmdline", O_RDONLY, 0);
    if (fd >= 0) {
        for (;;) {
            if (total + 1 >= cap) {
                size_t new_cap = cap * 2;
                char *nb = (abuf == g_argv_buf) ? (char *)malloc(new_cap) : (char *)realloc(abuf, new_cap);
                if (!nb) break;
                if (abuf == g_argv_buf) memcpy(nb, g_argv_buf, total);
                abuf = nb;
                cap = new_cap;
            }
            ssize_t n = read(fd, abuf + total, cap - 1 - total);
            if (n <= 0) break;
            total += (size_t)n;
        }
        close(fd);
    }
    if (total == 0) {
        g_argv_ptrs[0] = "guest.wasm";
        g_argv_ptrs[1] = NULL;
        *out_argc = 1;
        *out_argv = g_argv_ptrs;
        return;
    }
    abuf[total] = '\0';
    char **ptrs = g_argv_ptrs;
    size_t pcap = sizeof(g_argv_ptrs) / sizeof(g_argv_ptrs[0]);
    size_t argc = 0;
    size_t i = 0;
    while (i < total) {
        if (argc + 1 >= pcap) {
            size_t new_pcap = pcap * 2;
            char **np = (ptrs == g_argv_ptrs)
                ? (char **)malloc(new_pcap * sizeof(char *))
                : (char **)realloc(ptrs, new_pcap * sizeof(char *));
            if (!np) break;
            if (ptrs == g_argv_ptrs) memcpy(np, g_argv_ptrs, argc * sizeof(char *));
            ptrs = np;
            pcap = new_pcap;
        }
        ptrs[argc++] = &abuf[i];
        while (i < total && abuf[i] != '\0') ++i;
        ++i; // consume terminating NUL
    }
    ptrs[argc] = NULL;
    *out_argc = (int)argc;
    *out_argv = ptrs;
}

extern int main(int argc, char **argv);
void _start(void) {
    vmia_init_environ();
    int argc = 1;
    char **argv = g_argv_ptrs;
    vmia_init_argv(&argc, &argv);
    errno = 0;
    int rc = main(argc, argv);
    exit(rc);
}
