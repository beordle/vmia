#define _GNU_SOURCE
#include <stddef.h>
#include <stdarg.h>
#include <stdint.h>
#include <string.h>
#include <errno.h>
#include <fcntl.h>
#include <unistd.h>
#include <time.h>
#include <sys/time.h>
#include <stdlib.h>
#include <sys/statfs.h>
#include <sys/times.h>
#include <sys/sysinfo.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <dlfcn.h>
#include <signal.h>
#include <setjmp.h>
#include "ksigaction.h"

__attribute__((import_module("vmia"), import_name("syscall")))
extern int64_t vmia_syscall(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

__attribute__((import_module("vmia"), import_name("syscall_noblock")))
extern int64_t vmia_syscall_noblock(int64_t nr, int64_t a0, int64_t a1, int64_t a2, int64_t a3, int64_t a4, int64_t a5);

/* Thread pointer set by musl's __init_tp() via __set_thread_area(). */
uintptr_t __vmia_tp = 0;

/* Zig strips these 5 core string/mem units from its bundled musl/src/string/ (replacing them
 * with zig_c builtins when targeting linux-musl); marked weak so full upstream musl-1.2.5 wins. */
__attribute__((__weak__)) void *memcpy(void *restrict dst, const void *restrict src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0; i < n; ++i) d[i] = s[i];
    return dst;
}
__attribute__((__weak__)) void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        for (size_t i = 0; i < n; ++i) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0; --i) d[i - 1] = s[i - 1];
    }
    return dst;
}
__attribute__((__weak__)) size_t strlen(const char *s) {
    size_t n = 0;
    while (s[n]) ++n;
    return n;
}
__attribute__((__weak__)) int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { ++a; ++b; }
    return (unsigned char)*a - (unsigned char)*b;
}
__attribute__((__weak__)) int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0; i < n; ++i) {
        if (a[i] != b[i] || !a[i]) return (unsigned char)a[i] - (unsigned char)b[i];
    }
    return 0;
}

/* ---- Syscall numbers (Linux AArch64 / asm-generic) ---- */
enum {
    VNR_STATFS = 43,
    VNR_FSTATFS = 44,
    VNR_TRUNCATE = 45,
    VNR_FTRUNCATE = 46,
    VNR_FALLOCATE = 47,
    VNR_OPENAT = 56,
    VNR_CLOSE = 57,
    VNR_LSEEK = 62,
    VNR_READ = 63,
    VNR_WRITE = 64,
    VNR_READV = 65,
    VNR_WRITEV = 66,
    VNR_PREAD64 = 67,
    VNR_PWRITE64 = 68,
    VNR_PREADV = 69,
    VNR_PWRITEV = 70,
    VNR_PSELECT6 = 72,
    VNR_PPOLL = 73,
    VNR_TIMERFD_SETTIME = 86,
    VNR_TIMERFD_GETTIME = 87,
    VNR_UTIMENSAT = 88,
    VNR_EXIT = 93,
    VNR_EXIT_GROUP = 94,
    VNR_WAITID = 95,
    VNR_SET_TID_ADDRESS = 96,
    VNR_FUTEX = 98,
    VNR_NANOSLEEP = 101,
    VNR_GETITIMER = 102,
    VNR_SETITIMER = 103,
    VNR_TIMER_CREATE = 107,
    VNR_TIMER_GETTIME = 108,
    VNR_TIMER_SETTIME = 110,
    VNR_CLOCK_SETTIME = 112,
    VNR_CLOCK_GETTIME = 113,
    VNR_CLOCK_GETRES = 114,
    VNR_CLOCK_NANOSLEEP = 115,
    VNR_SIGALTSTACK = 132,
    VNR_RT_SIGACTION = 134,
    VNR_RT_SIGPROCMASK = 135,
    VNR_RT_SIGTIMEDWAIT = 137,
    VNR_RT_SIGQUEUEINFO = 138,
    VNR_TIMES = 153,
    VNR_GETRUSAGE = 165,
    VNR_GETPID = 172,
    VNR_SYSINFO = 179,
    VNR_SETSOCKOPT = 208,
    VNR_GETSOCKOPT = 209,
    VNR_SENDMSG = 211,
    VNR_RECVMSG = 212,
    VNR_BRK = 214,
    VNR_MUNMAP = 215,
    VNR_MREMAP = 216,
    VNR_EXECVE = 221,
    VNR_MMAP = 222,
    VNR_FADVISE64 = 223,
    VNR_MPROTECT = 226,
    VNR_MSYNC = 227,
    VNR_MADVISE = 233,
    VNR_RT_TGSIGQUEUEINFO = 240,
    VNR_RECVMMSG = 243,
    VNR_WAIT4 = 260,
    VNR_SENDMMSG = 269,
    VNR_PREADV2 = 286,
    VNR_PWRITEV2 = 287,
    VNR_EPOLL_PWAIT2 = 441,
    VNR_VMIA_DLOPEN = 0x564d0001,
    VNR_VMIA_DLSYM = 0x564d0002,
    VNR_VMIA_DLCLOSE = 0x564d0003,
};

static inline int64_t vmia_arg(long x) {
    if (x < 0) {
        uint64_t mem_bytes = (uint64_t)__builtin_wasm_memory_size(0) << 16;
        if ((uint64_t)(uint32_t)x >= mem_bytes) return (int64_t)x;
    }
    return (int64_t)(uint32_t)x;
}

static inline int64_t vmia_ll(long lo, long hi) {
    return (int64_t)(((uint64_t)(uint32_t)lo) | ((uint64_t)(uint32_t)hi << 32));
}

/* ---- Wasm linear memory brk / mmap / MAP_SHARED memfd ---- */
typedef struct {
    void *addr;
    size_t len;
    int fd;
    int64_t offset;
} vmia_shm_t;

static vmia_shm_t g_shm[32];
static uintptr_t g_brk_start = 0;
static uintptr_t g_brk_cur = 0;
static uintptr_t g_brk_end = 0;

/* 64 KiB page reuse pool for vmia_sys_mmap / vmia_sys_munmap.
 * Wasm linear memory cannot shrink, so recycling unmapped 64 KiB extents keeps
 * linear memory flat across repeated large allocations (e.g. slicing / CSG runs). */
#define VMIA_FREE_EXTENTS_MAX 256
#define VMIA_MMAP_TRACK_MAX   256

typedef struct {
    uintptr_t base;
    size_t pages;
} vmia_free_extent_t;

typedef struct {
    uintptr_t base;
    size_t orig_len;
    size_t pages;
    int recyclable;
} vmia_mmap_track_t;

static vmia_free_extent_t g_free_extents[VMIA_FREE_EXTENTS_MAX];
static size_t g_free_extents_len = 0;
static vmia_mmap_track_t g_mmap_track[VMIA_MMAP_TRACK_MAX];

static void vmia_free_pages_put(uintptr_t base, size_t pages) {
    if (pages == 0 || (base & 65535u) != 0) return;
    /* Never recycle pages overlapping the brk heap. */
    uintptr_t end = base + (pages << 16);
    if (g_brk_start && base < g_brk_end && end > g_brk_start) return;

    /* Find sorted insertion index by base. */
    size_t idx = 0;
    while (idx < g_free_extents_len && g_free_extents[idx].base < base) idx++;

    /* Reject duplicates / overlaps with neighbors. */
    if (idx > 0) {
        uintptr_t prev_end = g_free_extents[idx - 1].base + (g_free_extents[idx - 1].pages << 16);
        if (prev_end > base) return;
    }
    if (idx < g_free_extents_len && end > g_free_extents[idx].base) return;

    int merge_prev = (idx > 0 &&
                      g_free_extents[idx - 1].base + (g_free_extents[idx - 1].pages << 16) == base);
    int merge_next = (idx < g_free_extents_len && end == g_free_extents[idx].base);

    if (merge_prev && merge_next) {
        g_free_extents[idx - 1].pages += pages + g_free_extents[idx].pages;
        for (size_t j = idx; j + 1 < g_free_extents_len; ++j)
            g_free_extents[j] = g_free_extents[j + 1];
        g_free_extents_len--;
    } else if (merge_prev) {
        g_free_extents[idx - 1].pages += pages;
    } else if (merge_next) {
        g_free_extents[idx].base = base;
        g_free_extents[idx].pages += pages;
    } else if (g_free_extents_len < VMIA_FREE_EXTENTS_MAX) {
        for (size_t j = g_free_extents_len; j > idx; --j)
            g_free_extents[j] = g_free_extents[j - 1];
        g_free_extents[idx].base = base;
        g_free_extents[idx].pages = pages;
        g_free_extents_len++;
    }
}

static void *vmia_free_pages_get(size_t pages) {
    size_t best = VMIA_FREE_EXTENTS_MAX;
    size_t best_pages = (size_t)-1;
    for (size_t i = 0; i < g_free_extents_len; ++i) {
        if (g_free_extents[i].pages >= pages && g_free_extents[i].pages < best_pages) {
            best = i;
            best_pages = g_free_extents[i].pages;
            if (best_pages == pages) break;
        }
    }
    if (best == VMIA_FREE_EXTENTS_MAX) return NULL;
    uintptr_t base = g_free_extents[best].base;
    if (g_free_extents[best].pages == pages) {
        for (size_t j = best; j + 1 < g_free_extents_len; ++j)
            g_free_extents[j] = g_free_extents[j + 1];
        g_free_extents_len--;
    } else {
        g_free_extents[best].base += pages << 16;
        g_free_extents[best].pages -= pages;
    }
    return (void *)base;
}

static void vmia_mmap_track_add(uintptr_t base, size_t orig_len, size_t pages, int recyclable) {
    for (size_t i = 0; i < VMIA_MMAP_TRACK_MAX; ++i) {
        if (g_mmap_track[i].base == 0) {
            g_mmap_track[i].base = base;
            g_mmap_track[i].orig_len = orig_len;
            g_mmap_track[i].pages = pages;
            g_mmap_track[i].recyclable = recyclable;
            return;
        }
    }
}

static void vmia_flush_shm(void) {
    for (size_t i = 0; i < 32; ++i) {
        if (g_shm[i].addr && g_shm[i].fd >= 0) {
            (void)vmia_syscall(VNR_PWRITE64, g_shm[i].fd, (int64_t)(uintptr_t)g_shm[i].addr,
                               (int64_t)g_shm[i].len, g_shm[i].offset, 0, 0);
        }
    }
}

static long vmia_sys_brk(uintptr_t req) {
    if (!g_brk_cur) {
        long prev = __builtin_wasm_memory_grow(0, 4);
        if (prev < 0) return 0;
        g_brk_start = (uintptr_t)prev << 16;
        g_brk_cur = g_brk_start;
        g_brk_end = g_brk_cur + (4u << 16);
    }
    if (req == 0 || req < g_brk_start) return (long)g_brk_cur;
    if (req <= g_brk_end) {
        g_brk_cur = req;
        return (long)g_brk_cur;
    }
    uintptr_t top = (uintptr_t)__builtin_wasm_memory_size(0) << 16;
    if (top != g_brk_end) {
        /* External memory.grow() happened (e.g. dlopen/mmap); cannot extend brk contiguously. */
        return (long)g_brk_cur;
    }
    uint64_t delta = (uint64_t)req - (uint64_t)g_brk_end;
    if (delta > 0x7fff0000ULL) return (long)g_brk_cur;
    size_t extra = (size_t)((delta + 65535ULL) >> 16);
    if (extra < 4) extra = 4;
    long prev = __builtin_wasm_memory_grow(0, extra);
    if (prev < 0) return (long)g_brk_cur;
    uintptr_t base = (uintptr_t)prev << 16;
    if (base != g_brk_end) return (long)g_brk_cur;
    g_brk_end += extra << 16;
    g_brk_cur = req;
    return (long)g_brk_cur;
}

static long vmia_sys_mmap(size_t length, int prot, int flags, int fd, int64_t offset) {
    if (length == 0) return -EINVAL;
    if (!(flags & MAP_ANONYMOUS) && fd < 0) return -EBADF;
    if (flags & MAP_FIXED) return -ENOMEM;
    if (length > 0x7fff0000u) return -ENOMEM;
    size_t pages = (length + 65535u) >> 16;
    int reused = 0;
    void *buf = vmia_free_pages_get(pages);
    if (buf) {
        reused = 1;
    } else {
        long prev = __builtin_wasm_memory_grow(0, pages);
        if (prev < 0) return -ENOMEM;
        buf = (void *)((uintptr_t)prev << 16);
    }
    if (flags & MAP_ANONYMOUS) {
        /* Fresh wasm pages are zero-initialized; reused pages must be cleared. */
        if (reused) memset(buf, 0, pages << 16);
        vmia_mmap_track_add((uintptr_t)buf, length, pages, 1);
        return (long)(uintptr_t)buf;
    }
    size_t got = 0;
    while (got < length) {
        int64_t n = vmia_syscall(VNR_PREAD64, fd, (int64_t)(uintptr_t)((unsigned char *)buf + got),
                                 (int64_t)(length - got), offset + (int64_t)got, 0, 0);
        if (n < 0) {
            if (got == 0) {
                /* Non-seekable / device fd (e.g. /dev/dri/renderD128): map directly in kernel WasmSpace. */
                int64_t r = vmia_syscall(222 /* VNR_MMAP */, (int64_t)(uintptr_t)buf, (int64_t)length,
                                         prot, flags | MAP_FIXED, fd, offset);
                if (r >= 0) {
                    vmia_mmap_track_add((uintptr_t)buf, length, pages, 0);
                    return (long)(uintptr_t)buf;
                }
            }
            vmia_free_pages_put((uintptr_t)buf, pages);
            return (long)n;
        }
        if (n == 0) break;
        got += (size_t)n;
    }
    if (reused && got < (pages << 16)) {
        memset((unsigned char *)buf + got, 0, (pages << 16) - got);
    }
    vmia_mmap_track_add((uintptr_t)buf, length, pages, 1);
    if ((flags & MAP_SHARED) && (prot & PROT_WRITE)) {
        for (size_t i = 0; i < 32; ++i) {
            if (!g_shm[i].addr) {
                g_shm[i].addr = buf;
                g_shm[i].len = got;
                g_shm[i].fd = (int)vmia_syscall(25 /* NR_FCNTL */, fd, 1030 /* F_DUPFD_CLOEXEC */, 0, 0, 0, 0);
                g_shm[i].offset = offset;
                break;
            }
        }
    }
    return (long)(uintptr_t)buf;
}

/* Override musl's weak mmap alias so 64-bit off_t (e.g. DRM MAP_SHIFT=32 offsets) is never
 * truncated to 32-bit long by __syscall(SYS_mmap, ...). */
void *mmap(void *start, size_t len, int prot, int flags, int fd, off_t off) {
    (void)start;
    if ((uint64_t)off & 4095ULL) {
        errno = EINVAL;
        return (void *)-1;
    }
    long r = vmia_sys_mmap(len, prot, flags, fd, (int64_t)off);
    if (r < 0 && r > -4096) {
        errno = (int)-r;
        return (void *)-1;
    }
    return (void *)(uintptr_t)r;
}

static long vmia_sys_munmap(void *addr, size_t length) {
    if (length == 0 || ((uintptr_t)addr & 4095u) != 0) return -EINVAL;
    if (!addr) return 0;
    for (size_t i = 0; i < 32; ++i) {
        if (g_shm[i].addr == addr) {
            if (g_shm[i].fd >= 0) {
                (void)vmia_syscall(VNR_PWRITE64, g_shm[i].fd, (int64_t)(uintptr_t)g_shm[i].addr,
                                   (int64_t)g_shm[i].len, g_shm[i].offset, 0, 0);
                (void)vmia_syscall(VNR_CLOSE, g_shm[i].fd, 0, 0, 0, 0, 0);
            }
            g_shm[i].addr = NULL;
            g_shm[i].fd = -1;
            break;
        }
    }
    uintptr_t uaddr = (uintptr_t)addr;
    /* Check tracked allocations first so full unmaps of non-64K-multiple lengths
     * reclaim all allocated 64 KiB pages, while device-fd mappings stay unrecycled. */
    for (size_t i = 0; i < VMIA_MMAP_TRACK_MAX; ++i) {
        if (g_mmap_track[i].base == uaddr) {
            size_t tpages = g_mmap_track[i].pages;
            size_t tlen = g_mmap_track[i].orig_len;
            int rec = g_mmap_track[i].recyclable;
            if (length >= tlen || ((length + 65535u) >> 16) >= tpages) {
                g_mmap_track[i].base = 0;
                if (rec) vmia_free_pages_put(uaddr, tpages);
                return 0;
            }
            if (!rec) return 0;
            break;
        }
    }
    /* Conservative fallback for untracked or partial unmaps: only recycle whole
     * 64 KiB pages strictly inside [addr, addr + length). */
    uintptr_t pstart = (uaddr + 65535u) & ~((uintptr_t)65535u);
    uintptr_t pend = (uaddr + length) & ~((uintptr_t)65535u);
    if (pend > pstart) {
        vmia_free_pages_put(pstart, (pend - pstart) >> 16);
    }
    return 0;
}

/* ---- 32 -> 64-bit ABI struct adapters ---- */
typedef struct {
    int64_t tv_sec;
    int64_t tv_nsec;
} vmia_ts64_t;

typedef struct {
    uint64_t iov_base;
    uint64_t iov_len;
} vmia_iov64_t;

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
} vmia_msghdr64_t;

static long vmia_sys_rwv(long nr, int fd, const struct iovec *iov, int iovcnt) {
    if (iovcnt < 0 || iovcnt > 1024) return -EINVAL;
    if (iovcnt == 0) return 0;
    if (!iov) return -EFAULT;
    if (nr == VNR_WRITEV) vmia_flush_shm();
    vmia_iov64_t iov64_stk[64];
    vmia_iov64_t *iov64 = (iovcnt <= 64) ? iov64_stk : (vmia_iov64_t *)malloc((size_t)iovcnt * sizeof(vmia_iov64_t));
    if (!iov64) return -ENOMEM;
    for (int i = 0; i < iovcnt; ++i) {
        iov64[i].iov_base = (uint64_t)(uintptr_t)iov[i].iov_base;
        iov64[i].iov_len = (uint64_t)iov[i].iov_len;
    }
    int64_t r = vmia_syscall(nr, fd, (int64_t)(uintptr_t)iov64, iovcnt, 0, 0, 0);
    if (iov64 != iov64_stk) free(iov64);
    return (long)r;
}

static long vmia_sys_msghdr(long nr, int fd, struct msghdr *msg, int flags) {
    if (!msg) return -EFAULT;
    if (nr == VNR_SENDMSG) vmia_flush_shm();
    int n = (int)msg->msg_iovlen;
    if (n < 0 || n > 1024) return -EINVAL;
    if (n > 0 && !msg->msg_iov) return -EFAULT;
    vmia_iov64_t iov64_stk[64];
    vmia_iov64_t *iov64 = (n <= 64) ? iov64_stk : (vmia_iov64_t *)malloc((size_t)n * sizeof(vmia_iov64_t));
    if (!iov64) return -ENOMEM;
    for (int i = 0; i < n; ++i) {
        iov64[i].iov_base = (uint64_t)(uintptr_t)msg->msg_iov[i].iov_base;
        iov64[i].iov_len = (uint64_t)msg->msg_iov[i].iov_len;
    }

    /* Translate 32-bit cmsghdr (12B header, 4B align) <-> 64-bit cmsghdr (16B header, 8B align). */
    unsigned char kctrl_stk[512];
    unsigned char *kctrl = NULL;
    size_t kctrl_len = 0;
    if (!msg->msg_control && msg->msg_controllen > 0) {
        if (iov64 != iov64_stk) free(iov64);
        return -EFAULT;
    }
    if (msg->msg_control && msg->msg_controllen > 0) {
        if (msg->msg_controllen > 65536u) {
            if (iov64 != iov64_stk) free(iov64);
            return (nr == VNR_SENDMSG) ? -ENOBUFS : -EINVAL;
        }
        if (nr == VNR_SENDMSG) {
            if (msg->msg_controllen < 12) {
                if (iov64 != iov64_stk) free(iov64);
                return -EINVAL;
            }
            size_t cap = msg->msg_controllen * 2 + 64;
            kctrl = (cap <= sizeof(kctrl_stk)) ? kctrl_stk : (unsigned char *)malloc(cap);
            if (!kctrl) { if (iov64 != iov64_stk) free(iov64); return -ENOMEM; }
            const unsigned char *src = (const unsigned char *)msg->msg_control;
            size_t src_len = msg->msg_controllen, soff = 0, doff = 0;
            while (soff + 12 <= src_len) {
                uint32_t clen32; int32_t lvl, typ;
                memcpy(&clen32, src + soff, 4);
                memcpy(&lvl, src + soff + 4, 4);
                memcpy(&typ, src + soff + 8, 4);
                if (clen32 < 12 || clen32 > src_len - soff) {
                    if (kctrl != kctrl_stk) free(kctrl);
                    if (iov64 != iov64_stk) free(iov64);
                    return -EINVAL;
                }
                size_t data_len = clen32 - 12;
                uint64_t clen64 = 16ULL + (uint64_t)data_len;
                size_t step64 = (size_t)((clen64 + 7ULL) & ~7ULL);
                if (doff + step64 > cap) {
                    if (kctrl != kctrl_stk) free(kctrl);
                    if (iov64 != iov64_stk) free(iov64);
                    return -EINVAL;
                }
                memset(kctrl + doff, 0, step64);
                memcpy(kctrl + doff, &clen64, 8);
                memcpy(kctrl + doff + 8, &lvl, 4);
                memcpy(kctrl + doff + 12, &typ, 4);
                if (data_len) memcpy(kctrl + doff + 16, src + soff + 12, data_len);
                doff += step64;
                soff += (clen32 + 3u) & ~3u;
            }
            kctrl_len = doff;
        } else {
            kctrl_len = msg->msg_controllen * 2 + 64;
            kctrl = (kctrl_len <= sizeof(kctrl_stk)) ? kctrl_stk : (unsigned char *)malloc(kctrl_len);
            if (!kctrl) { if (iov64 != iov64_stk) free(iov64); return -ENOMEM; }
            memset(kctrl, 0, kctrl_len);
        }
    }

    vmia_msghdr64_t mh64 = {
        .msg_name = (uint64_t)(uintptr_t)msg->msg_name,
        .msg_namelen = msg->msg_namelen,
        ._pad0 = 0,
        .msg_iov = (uint64_t)(uintptr_t)iov64,
        .msg_iovlen = (uint64_t)n,
        .msg_control = (uint64_t)(uintptr_t)kctrl,
        .msg_controllen = (uint64_t)kctrl_len,
        .msg_flags = (nr == VNR_SENDMSG) ? msg->msg_flags : 0,
        ._pad1 = 0,
    };
    int64_t r = vmia_syscall(nr, fd, (int64_t)(uintptr_t)&mh64, flags, 0, 0, 0);
    if (r >= 0 && nr == VNR_RECVMSG) {
        msg->msg_namelen = mh64.msg_namelen;
        msg->msg_flags = mh64.msg_flags;
        if (kctrl && msg->msg_control) {
            unsigned char *dst = (unsigned char *)msg->msg_control;
            size_t dst_cap = msg->msg_controllen, doff = 0, soff = 0;
            size_t got_ctrl = (size_t)mh64.msg_controllen;
            if (got_ctrl > kctrl_len) got_ctrl = kctrl_len;
            int truncated = 0;
            while (soff + 16 <= got_ctrl) {
                uint64_t clen64; int32_t lvl, typ;
                memcpy(&clen64, kctrl + soff, 8);
                memcpy(&lvl, kctrl + soff + 8, 4);
                memcpy(&typ, kctrl + soff + 12, 4);
                if (clen64 < 16 || clen64 > got_ctrl - soff) break;
                size_t data_len = (size_t)(clen64 - 16);
                uint32_t clen32 = 12u + (uint32_t)data_len;
                size_t step32 = (clen32 + 3u) & ~3u;
                if (truncated || doff + clen32 > dst_cap) {
                    truncated = 1;
                    msg->msg_flags |= MSG_CTRUNC;
                    /* Close any undelivered SCM_RIGHTS fds installed by the kernel so none leak. */
                    if (lvl == SOL_SOCKET && typ == SCM_RIGHTS) {
                        for (size_t fi = 0; fi + 4 <= data_len; fi += 4) {
                            int32_t drop_fd;
                            memcpy(&drop_fd, kctrl + soff + 16 + fi, 4);
                            if (drop_fd >= 0) (void)vmia_syscall(VNR_CLOSE, drop_fd, 0, 0, 0, 0, 0);
                        }
                    }
                    soff += (size_t)((clen64 + 7ULL) & ~7ULL);
                    continue;
                }
                size_t clear_len = (doff + step32 <= dst_cap) ? step32 : (dst_cap - doff);
                memset(dst + doff, 0, clear_len);
                memcpy(dst + doff, &clen32, 4);
                memcpy(dst + doff + 4, &lvl, 4);
                memcpy(dst + doff + 8, &typ, 4);
                if (data_len) memcpy(dst + doff + 12, kctrl + soff + 16, data_len);
                doff += (doff + step32 <= dst_cap) ? step32 : clen32;
                soff += (size_t)((clen64 + 7ULL) & ~7ULL);
            }
            msg->msg_controllen = (socklen_t)doff;
        } else {
            msg->msg_controllen = 0;
        }
    }
    if (kctrl && kctrl != kctrl_stk) free(kctrl);
    if (iov64 != iov64_stk) free(iov64);
    return (long)r;
}

typedef struct {
    uint64_t handler;
    uint64_t flags;
    uint64_t restorer;
    uint64_t mask;
} vmia_ksigaction64_t;

static long vmia_sys_rt_sigaction(int sig, const struct k_sigaction *act, struct k_sigaction *oldact, size_t sigsetsize) {
    vmia_ksigaction64_t kact64, kold64;
    if (act) {
        kact64.handler = (uint64_t)(uintptr_t)act->handler;
        kact64.flags = (uint64_t)act->flags;
#ifdef SA_RESTORER
        kact64.restorer = (uint64_t)(uintptr_t)act->restorer;
#else
        kact64.restorer = 0;
#endif
        kact64.mask = ((uint64_t)act->mask[1] << 32) | (uint64_t)act->mask[0];
    }
    int64_t r = vmia_syscall(VNR_RT_SIGACTION, sig,
                             act ? (int64_t)(uintptr_t)&kact64 : 0,
                             oldact ? (int64_t)(uintptr_t)&kold64 : 0,
                             (int64_t)sigsetsize, 0, 0);
    if (r == 0 && oldact) {
        oldact->handler = (void (*)(int))(uintptr_t)kold64.handler;
        oldact->flags = (unsigned long)kold64.flags;
#ifdef SA_RESTORER
        oldact->restorer = (void (*)(void))(uintptr_t)kold64.restorer;
#endif
        oldact->mask[0] = (unsigned)(kold64.mask & 0xffffffffULL);
        oldact->mask[1] = (unsigned)(kold64.mask >> 32);
    }
    return (long)r;
}

static long vmia_sys_execve(const char *path, char *const argv[], char *const envp[]) {
    if (!path) return -EFAULT;
    size_t ac = 0, ec = 0;
    if (argv) while (argv[ac]) ++ac;
    if (envp) while (envp[ec]) ++ec;
    uint64_t argv_stk[256], envp_stk[256];
    uint64_t *argv64 = (ac < 256) ? argv_stk : (uint64_t *)malloc((ac + 1) * sizeof(uint64_t));
    uint64_t *envp64 = (ec < 256) ? envp_stk : (uint64_t *)malloc((ec + 1) * sizeof(uint64_t));
    if (!argv64 || !envp64) {
        if (argv64 && argv64 != argv_stk) free(argv64);
        if (envp64 && envp64 != envp_stk) free(envp64);
        return -ENOMEM;
    }
    for (size_t i = 0; i < ac; ++i) argv64[i] = (uint64_t)(uintptr_t)argv[i];
    argv64[ac] = 0;
    for (size_t i = 0; i < ec; ++i) envp64[i] = (uint64_t)(uintptr_t)envp[i];
    envp64[ec] = 0;
    int64_t r = vmia_syscall(VNR_EXECVE, (int64_t)(uintptr_t)path,
                             (int64_t)(uintptr_t)argv64, (int64_t)(uintptr_t)envp64, 0, 0, 0);
    if (argv64 != argv_stk) free(argv64);
    if (envp64 != envp_stk) free(envp64);
    return (long)r;
}

/* Full 64-bit off_t lseek (avoids 32-bit long truncation of offset & return value). */
off_t __lseek(int fd, off_t offset, int whence) {
    int64_t r = vmia_syscall(VNR_LSEEK, fd, (int64_t)offset, whence, 0, 0, 0);
    if (r < 0 && r >= -4095) {
        errno = (int)(-r);
        return (off_t)-1;
    }
    return (off_t)r;
}
__attribute__((__weak__, __alias__("__lseek"))) off_t lseek(int fd, off_t offset, int whence);

long __vmia_musl_syscall_noblock(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    switch (n) {
        case VNR_BRK:
            return vmia_sys_brk((uintptr_t)a0);
        case VNR_MMAP:
            return vmia_sys_mmap((size_t)(uint32_t)a1, (int)a2, (int)a3, (int)a4, (int64_t)(uint32_t)a5);
        case VNR_MUNMAP:
            return vmia_sys_munmap((void *)(uintptr_t)a0, (size_t)(uint32_t)a1);
        case VNR_MSYNC:
            vmia_flush_shm();
            return 0;
        case VNR_MREMAP:
            return -ENOSYS;
        case VNR_MPROTECT:
        case VNR_MADVISE:
            return 0;
        case VNR_SET_TID_ADDRESS:
            return (long)vmia_syscall_noblock(VNR_GETPID, 0, 0, 0, 0, 0, 0);
        case VNR_RT_SIGPROCMASK:
            return (long)vmia_syscall_noblock(VNR_RT_SIGPROCMASK, a0, vmia_arg(a1), vmia_arg(a2), (int64_t)(uint32_t)a3, 0, 0);
        case VNR_TRUNCATE:
            return (long)vmia_syscall_noblock(VNR_TRUNCATE, vmia_arg(a0), vmia_ll(a1, a2), 0, 0, 0, 0);
        case VNR_FTRUNCATE:
            return (long)vmia_syscall_noblock(VNR_FTRUNCATE, a0, vmia_ll(a1, a2), 0, 0, 0, 0);
        default:
            return (long)vmia_syscall_noblock(n, vmia_arg(a0), vmia_arg(a1), vmia_arg(a2), vmia_arg(a3), vmia_arg(a4), vmia_arg(a5));
    }
}

long __vmia_musl_syscall(long n, long a0, long a1, long a2, long a3, long a4, long a5) {
    switch (n) {
        case VNR_BRK:
            return vmia_sys_brk((uintptr_t)a0);
        case VNR_MMAP:
            return vmia_sys_mmap((size_t)(uint32_t)a1, (int)a2, (int)a3, (int)a4, (int64_t)(uint32_t)a5);
        case VNR_MUNMAP:
            return vmia_sys_munmap((void *)(uintptr_t)a0, (size_t)(uint32_t)a1);
        case VNR_MSYNC:
            vmia_flush_shm();
            return 0;
        case VNR_MREMAP:
            return -ENOSYS;
        case VNR_MPROTECT:
        case VNR_MADVISE:
            return 0;
        case VNR_EXIT:
        case VNR_EXIT_GROUP:
            vmia_flush_shm();
            return (long)vmia_syscall(n, a0, 0, 0, 0, 0, 0);
        case VNR_WRITE:
            vmia_flush_shm();
            return (long)vmia_syscall(VNR_WRITE, a0, vmia_arg(a1), vmia_arg(a2), 0, 0, 0);
        case VNR_RECVMMSG:
        case VNR_SENDMMSG:
            return -ENOSYS;
        case VNR_SET_TID_ADDRESS:
            return (long)vmia_syscall(VNR_GETPID, 0, 0, 0, 0, 0, 0);
        case VNR_RT_SIGACTION:
            return vmia_sys_rt_sigaction((int)a0, (const struct k_sigaction *)(uintptr_t)a1,
                                         (struct k_sigaction *)(uintptr_t)a2, (size_t)(uint32_t)a3);
        case VNR_RT_SIGPROCMASK:
            return (long)vmia_syscall(VNR_RT_SIGPROCMASK, a0, vmia_arg(a1), vmia_arg(a2), (int64_t)(uint32_t)a3, 0, 0);
        case VNR_TRUNCATE:
            return (long)vmia_syscall(VNR_TRUNCATE, vmia_arg(a0), vmia_ll(a1, a2), 0, 0, 0, 0);
        case VNR_FTRUNCATE:
            return (long)vmia_syscall(VNR_FTRUNCATE, a0, vmia_ll(a1, a2), 0, 0, 0, 0);
        case VNR_FALLOCATE:
            return (long)vmia_syscall(VNR_FALLOCATE, a0, a1, vmia_ll(a2, a3), vmia_ll(a4, a5), 0, 0);
        case VNR_FADVISE64:
            return (long)vmia_syscall(VNR_FADVISE64, a0, vmia_ll(a1, a2), vmia_ll(a3, a4), a5, 0, 0);
        case VNR_PREAD64:
            return (long)vmia_syscall(VNR_PREAD64, a0, vmia_arg(a1), vmia_arg(a2), vmia_ll(a3, a4), 0, 0);
        case VNR_PWRITE64:
            vmia_flush_shm();
            return (long)vmia_syscall(VNR_PWRITE64, a0, vmia_arg(a1), vmia_arg(a2), vmia_ll(a3, a4), 0, 0);
        case VNR_LSEEK:
            return (long)vmia_syscall(VNR_LSEEK, a0, (int64_t)a1, a2, 0, 0, 0);
        case VNR_READV:
        case VNR_WRITEV:
            return vmia_sys_rwv(n, (int)a0, (const struct iovec *)(uintptr_t)a1, (int)a2);
        case VNR_PREADV:
        case VNR_PWRITEV:
        case VNR_PREADV2:
        case VNR_PWRITEV2: {
            if (n == VNR_PWRITEV || n == VNR_PWRITEV2) vmia_flush_shm();
            const struct iovec *iov = (const struct iovec *)(uintptr_t)a1;
            int cnt = (int)a2;
            if (cnt < 0 || cnt > 1024) return -EINVAL;
            if (cnt > 0 && !iov) return -EFAULT;
            vmia_iov64_t iov64_stk[64];
            vmia_iov64_t *iov64 = (cnt <= 64) ? iov64_stk : (vmia_iov64_t *)malloc((size_t)cnt * sizeof(vmia_iov64_t));
            if (!iov64) return -ENOMEM;
            for (int i = 0; i < cnt; ++i) {
                iov64[i].iov_base = (uint64_t)(uintptr_t)iov[i].iov_base;
                iov64[i].iov_len = (uint64_t)iov[i].iov_len;
            }
            int64_t off64 = vmia_ll(a3, a4);
            int64_t fl = (n == VNR_PREADV2 || n == VNR_PWRITEV2) ? (int64_t)(uint32_t)a5 : 0;
            int64_t r = vmia_syscall(n, a0, (int64_t)(uintptr_t)iov64, cnt, off64, 0, fl);
            if (iov64 != iov64_stk) free(iov64);
            return (long)r;
        }
        case VNR_TIMERFD_SETTIME:
        case VNR_TIMERFD_GETTIME:
        case VNR_TIMER_SETTIME:
        case VNR_TIMER_GETTIME: {
            int is_set = (n == VNR_TIMERFD_SETTIME || n == VNR_TIMER_SETTIME);
            const struct itimerspec *nv = is_set ? (const struct itimerspec *)(uintptr_t)a2 : NULL;
            struct itimerspec *ov = is_set ? (struct itimerspec *)(uintptr_t)a3 : (struct itimerspec *)(uintptr_t)a1;
            vmia_ts64_t knv[2], kov[2] = {{0, 0}, {0, 0}};
            if (nv) {
                knv[0].tv_sec = nv->it_interval.tv_sec; knv[0].tv_nsec = (int64_t)nv->it_interval.tv_nsec;
                knv[1].tv_sec = nv->it_value.tv_sec; knv[1].tv_nsec = (int64_t)nv->it_value.tv_nsec;
            }
            int64_t r = is_set
                ? vmia_syscall(n, a0, a1, nv ? (int64_t)(uintptr_t)knv : 0, ov ? (int64_t)(uintptr_t)kov : 0, 0, 0)
                : vmia_syscall(n, a0, ov ? (int64_t)(uintptr_t)kov : 0, 0, 0, 0, 0);
            if (r == 0 && ov) {
                ov->it_interval.tv_sec = kov[0].tv_sec; ov->it_interval.tv_nsec = (long)kov[0].tv_nsec;
                ov->it_value.tv_sec = kov[1].tv_sec; ov->it_value.tv_nsec = (long)kov[1].tv_nsec;
            }
            return (long)r;
        }
        case VNR_TIMER_CREATE: {
            const uint32_t *ev32 = (const uint32_t *)(uintptr_t)a1;
            struct { uint64_t val; int32_t signo; int32_t notify; int32_t tid; int32_t _pad[11]; } kev64 = {0};
            if (ev32) {
                kev64.val = (uint64_t)ev32[0];
                kev64.signo = (int32_t)ev32[1];
                kev64.notify = (int32_t)ev32[2];
                kev64.tid = (int32_t)ev32[3];
            }
            return (long)vmia_syscall(VNR_TIMER_CREATE, a0, ev32 ? (int64_t)(uintptr_t)&kev64 : 0,
                                      vmia_arg(a2), 0, 0, 0);
        }
        case VNR_CLOCK_SETTIME: {
            const struct timespec *tp = (const struct timespec *)(uintptr_t)a1;
            if (!tp) return -EFAULT;
            vmia_ts64_t kts = { tp->tv_sec, (int64_t)tp->tv_nsec };
            return (long)vmia_syscall(VNR_CLOCK_SETTIME, a0, (int64_t)(uintptr_t)&kts, 0, 0, 0, 0);
        }
        case VNR_WAITID: {
            siginfo_t *si32 = (siginfo_t *)(uintptr_t)a2;
            long *ru32 = (long *)(uintptr_t)a4;
            uint32_t ksi64[32] = {0};
            int64_t kru64[18] = {0};
            int64_t r = vmia_syscall(VNR_WAITID, a0, a1,
                                     si32 ? (int64_t)(uintptr_t)ksi64 : 0, a3,
                                     ru32 ? (int64_t)(uintptr_t)kru64 : 0, 0);
            if (r == 0 && si32) {
                memset(si32, 0, sizeof(*si32));
                si32->si_signo = (int)ksi64[0];
                si32->si_errno = (int)ksi64[1];
                si32->si_code = (int)ksi64[2];
                si32->si_pid = (pid_t)ksi64[4];
                si32->si_uid = (uid_t)ksi64[5];
                si32->si_status = (int)ksi64[6];
            }
            if (r == 0 && ru32) {
                for (int i = 0; i < 18; ++i) ru32[i] = (long)kru64[i];
            }
            return (long)r;
        }
        case VNR_RT_SIGQUEUEINFO:
        case VNR_RT_TGSIGQUEUEINFO: {
            const siginfo_t *si32 = (const siginfo_t *)(uintptr_t)(n == VNR_RT_SIGQUEUEINFO ? a2 : a3);
            uint32_t ksi64[32] = {0};
            if (si32) {
                ksi64[0] = (uint32_t)si32->si_signo;
                ksi64[1] = (uint32_t)si32->si_errno;
                ksi64[2] = (uint32_t)si32->si_code;
                ksi64[4] = (uint32_t)si32->si_pid;
                ksi64[5] = (uint32_t)si32->si_uid;
                uint64_t sv = (uint64_t)(uintptr_t)si32->si_value.sival_ptr;
                memcpy(&ksi64[6], &sv, 8);
            }
            return (n == VNR_RT_SIGQUEUEINFO)
                ? (long)vmia_syscall(n, a0, a1, si32 ? (int64_t)(uintptr_t)ksi64 : 0, 0, 0, 0)
                : (long)vmia_syscall(n, a0, a1, a2, si32 ? (int64_t)(uintptr_t)ksi64 : 0, 0, 0);
        }
        case VNR_SETSOCKOPT:
        case VNR_GETSOCKOPT: {
            if (a1 == SOL_SOCKET && (a2 == 20 || a2 == 21 || a2 == 66 || a2 == 67)) {
                int is_old = (a2 == 20 || a2 == 21);
                if (n == VNR_SETSOCKOPT) {
                    if (!a3) return -EFAULT;
                    if (is_old) {
                        if ((uint32_t)a4 < 8) return -EINVAL;
                        const long *tv32 = (const long *)(uintptr_t)a3;
                        int64_t ktv[2] = { (int64_t)tv32[0], (int64_t)tv32[1] };
                        return (long)vmia_syscall(n, a0, a1, a2, (int64_t)(uintptr_t)ktv, 16, 0);
                    }
                    if ((uint32_t)a4 < sizeof(struct timeval)) return -EINVAL;
                    const struct timeval *tv = (const struct timeval *)(uintptr_t)a3;
                    int64_t ktv[2] = { tv->tv_sec, (int64_t)tv->tv_usec };
                    return (long)vmia_syscall(n, a0, a1, a2, (int64_t)(uintptr_t)ktv, 16, 0);
                }
                if (n == VNR_GETSOCKOPT) {
                    if (!a3 || !a4) return -EFAULT;
                    int32_t in_len = *(int32_t *)(uintptr_t)a4;
                    if (in_len < 0) return -EINVAL;
                    int64_t ktv[2] = {0, 0};
                    socklen_t klen = 16;
                    int64_t r = vmia_syscall(n, a0, a1, a2, (int64_t)(uintptr_t)ktv, (int64_t)(uintptr_t)&klen, 0);
                    if (r == 0) {
                        if (is_old) {
                            long out32[2] = { (long)ktv[0], (long)ktv[1] };
                            size_t copy = ((size_t)in_len < 8) ? (size_t)in_len : 8;
                            if (copy) memcpy((void *)(uintptr_t)a3, out32, copy);
                            *(socklen_t *)(uintptr_t)a4 = (socklen_t)copy;
                        } else {
                            struct timeval out_tv = { .tv_sec = ktv[0], .tv_usec = (suseconds_t)ktv[1] };
                            size_t copy = ((size_t)in_len < sizeof(out_tv)) ? (size_t)in_len : sizeof(out_tv);
                            if (copy) memcpy((void *)(uintptr_t)a3, &out_tv, copy);
                            *(socklen_t *)(uintptr_t)a4 = (socklen_t)copy;
                        }
                    }
                    return (long)r;
                }
            }
            return (long)vmia_syscall(n, vmia_arg(a0), vmia_arg(a1), vmia_arg(a2),
                                      vmia_arg(a3), vmia_arg(a4), vmia_arg(a5));
        }
        case VNR_EPOLL_PWAIT2: {
            const struct timespec *ts = (const struct timespec *)(uintptr_t)a3;
            vmia_ts64_t kts;
            if (ts) { kts.tv_sec = ts->tv_sec; kts.tv_nsec = (int64_t)ts->tv_nsec; }
            return (long)vmia_syscall(VNR_EPOLL_PWAIT2, a0, vmia_arg(a1), a2,
                                      ts ? (int64_t)(uintptr_t)&kts : 0, vmia_arg(a4), (int64_t)(uint32_t)a5);
        }
        case VNR_SENDMSG:
        case VNR_RECVMSG:
            return vmia_sys_msghdr(n, (int)a0, (struct msghdr *)(uintptr_t)a1, (int)a2);
        case VNR_EXECVE:
            return vmia_sys_execve((const char *)(uintptr_t)a0,
                                   (char *const *)(uintptr_t)a1,
                                   (char *const *)(uintptr_t)a2);
        case VNR_PSELECT6: {
            /* Without SYS_pselect6_time64, 32-bit musl passes long[2] (8 bytes), NOT struct timespec (16 bytes). */
            long *ts32 = (long *)(uintptr_t)a4;
            vmia_ts64_t kts;
            if (ts32) { kts.tv_sec = (int64_t)ts32[0]; kts.tv_nsec = (int64_t)ts32[1]; }
            struct { uint32_t ss; uint32_t ss_len; } *sp32 = (void *)(uintptr_t)a5;
            struct { uint64_t ss; uint64_t ss_len; } sp64;
            if (sp32) { sp64.ss = (uint64_t)sp32->ss; sp64.ss_len = (uint64_t)sp32->ss_len; }
            int64_t r = vmia_syscall(VNR_PSELECT6, a0, vmia_arg(a1), vmia_arg(a2), vmia_arg(a3),
                                     ts32 ? (int64_t)(uintptr_t)&kts : 0,
                                     sp32 ? (int64_t)(uintptr_t)&sp64 : 0);
            if (ts32) { ts32[0] = (long)kts.tv_sec; ts32[1] = (long)kts.tv_nsec; }
            return (long)r;
        }
        case VNR_PPOLL: {
            /* Without SYS_ppoll_time64, 32-bit musl passes long[2] (8 bytes), NOT struct timespec (16 bytes). */
            long *ts32 = (long *)(uintptr_t)a2;
            vmia_ts64_t kts;
            if (ts32) { kts.tv_sec = (int64_t)ts32[0]; kts.tv_nsec = (int64_t)ts32[1]; }
            int64_t r = vmia_syscall(VNR_PPOLL, vmia_arg(a0), vmia_arg(a1),
                                     ts32 ? (int64_t)(uintptr_t)&kts : 0,
                                     vmia_arg(a3), (int64_t)(uint32_t)a4, 0);
            if (ts32) { ts32[0] = (long)kts.tv_sec; ts32[1] = (long)kts.tv_nsec; }
            return (long)r;
        }
        case VNR_FUTEX: {
            int cmd = (int)a1 & 0x7f;
            if ((cmd == 0 /* FUTEX_WAIT */ || cmd == 9 /* FUTEX_WAIT_BITSET */) && a3) {
                const struct timespec *ts = (const struct timespec *)(uintptr_t)a3;
                vmia_ts64_t kts = { ts->tv_sec, (int64_t)ts->tv_nsec };
                return (long)vmia_syscall(VNR_FUTEX, vmia_arg(a0), a1, a2, (int64_t)(uintptr_t)&kts,
                                          vmia_arg(a4), a5);
            }
            return (long)vmia_syscall(VNR_FUTEX, vmia_arg(a0), a1, a2, vmia_arg(a3), vmia_arg(a4), a5);
        }
        case VNR_SIGALTSTACK: {
            typedef struct { uint64_t ss_sp; int32_t ss_flags; int32_t _pad; uint64_t ss_size; } vmia_stack64_t;
            const stack_t *ss = (const stack_t *)(uintptr_t)a0;
            stack_t *oss = (stack_t *)(uintptr_t)a1;
            vmia_stack64_t kss, koss = {0};
            if (ss) {
                kss.ss_sp = (uint64_t)(uintptr_t)ss->ss_sp;
                kss.ss_flags = ss->ss_flags;
                kss._pad = 0;
                kss.ss_size = (uint64_t)ss->ss_size;
            }
            int64_t r = vmia_syscall(VNR_SIGALTSTACK,
                                     ss ? (int64_t)(uintptr_t)&kss : 0,
                                     oss ? (int64_t)(uintptr_t)&koss : 0, 0, 0, 0, 0);
            if (r == 0 && oss) {
                oss->ss_sp = (void *)(uintptr_t)koss.ss_sp;
                oss->ss_flags = koss.ss_flags;
                oss->ss_size = (size_t)koss.ss_size;
            }
            return (long)r;
        }
        case VNR_TIMES: {
            struct tms *t32 = (struct tms *)(uintptr_t)a0;
            int64_t kt64[4] = {0};
            int64_t r = vmia_syscall(VNR_TIMES, t32 ? (int64_t)(uintptr_t)kt64 : 0, 0, 0, 0, 0, 0);
            if (r >= 0 && t32) {
                t32->tms_utime = (clock_t)kt64[0];
                t32->tms_stime = (clock_t)kt64[1];
                t32->tms_cutime = (clock_t)kt64[2];
                t32->tms_cstime = (clock_t)kt64[3];
            }
            return (long)r;
        }
        case VNR_SYSINFO: {
            typedef struct {
                int64_t uptime;
                uint64_t loads[3];
                uint64_t totalram, freeram, sharedram, bufferram, totalswap, freeswap;
                uint16_t procs;
                uint16_t _pad0;
                uint32_t _pad1;
                uint64_t totalhigh, freehigh;
                uint32_t mem_unit;
                char _f[8];
            } vmia_sysinfo64_t;
            struct sysinfo *si32 = (struct sysinfo *)(uintptr_t)a0;
            vmia_sysinfo64_t ksi = {0};
            int64_t r = vmia_syscall(VNR_SYSINFO, si32 ? (int64_t)(uintptr_t)&ksi : 0, 0, 0, 0, 0, 0);
            if (r == 0 && si32) {
                memset(si32, 0, sizeof(*si32));
                si32->uptime = (unsigned long)ksi.uptime;
                si32->loads[0] = (unsigned long)ksi.loads[0];
                si32->loads[1] = (unsigned long)ksi.loads[1];
                si32->loads[2] = (unsigned long)ksi.loads[2];
                si32->totalram = (unsigned long)ksi.totalram;
                si32->freeram = (unsigned long)ksi.freeram;
                si32->sharedram = (unsigned long)ksi.sharedram;
                si32->bufferram = (unsigned long)ksi.bufferram;
                si32->totalswap = (unsigned long)ksi.totalswap;
                si32->freeswap = (unsigned long)ksi.freeswap;
                si32->procs = ksi.procs;
                si32->totalhigh = (unsigned long)ksi.totalhigh;
                si32->freehigh = (unsigned long)ksi.freehigh;
                si32->mem_unit = ksi.mem_unit;
            }
            return (long)r;
        }
        case VNR_NANOSLEEP: {
            const struct timespec *req = (const struct timespec *)(uintptr_t)a0;
            struct timespec *rem = (struct timespec *)(uintptr_t)a1;
            if (!req) return -EFAULT;
            vmia_ts64_t kreq = { req->tv_sec, (int64_t)req->tv_nsec };
            vmia_ts64_t krem = { 0, 0 };
            int64_t r = vmia_syscall(VNR_NANOSLEEP, (int64_t)(uintptr_t)&kreq,
                                     rem ? (int64_t)(uintptr_t)&krem : 0, 0, 0, 0, 0);
            if (r == -EINTR && rem) { rem->tv_sec = krem.tv_sec; rem->tv_nsec = (long)krem.tv_nsec; }
            return (long)r;
        }
        case VNR_CLOCK_GETTIME:
        case VNR_CLOCK_GETRES: {
            struct timespec *tp = (struct timespec *)(uintptr_t)a1;
            vmia_ts64_t kts = { 0, 0 };
            int64_t r = vmia_syscall(n, a0, tp ? (int64_t)(uintptr_t)&kts : 0, 0, 0, 0, 0);
            if (r == 0 && tp) { tp->tv_sec = kts.tv_sec; tp->tv_nsec = (long)kts.tv_nsec; }
            return (long)r;
        }
        case VNR_CLOCK_NANOSLEEP: {
            const struct timespec *req = (const struct timespec *)(uintptr_t)a2;
            struct timespec *rem = (struct timespec *)(uintptr_t)a3;
            if (!req) return -EFAULT;
            vmia_ts64_t kreq = { req->tv_sec, (int64_t)req->tv_nsec };
            vmia_ts64_t krem = { 0, 0 };
            int64_t r = vmia_syscall(VNR_CLOCK_NANOSLEEP, a0, a1, (int64_t)(uintptr_t)&kreq,
                                     rem ? (int64_t)(uintptr_t)&krem : 0, 0, 0);
            if (r == -EINTR && rem && !(a1 & TIMER_ABSTIME)) { rem->tv_sec = krem.tv_sec; rem->tv_nsec = (long)krem.tv_nsec; }
            return (long)r;
        }
        case VNR_UTIMENSAT: {
            const struct timespec *ts = (const struct timespec *)(uintptr_t)a2;
            vmia_ts64_t kts[2];
            if (ts) {
                kts[0].tv_sec = ts[0].tv_sec; kts[0].tv_nsec = (int64_t)ts[0].tv_nsec;
                kts[1].tv_sec = ts[1].tv_sec; kts[1].tv_nsec = (int64_t)ts[1].tv_nsec;
            }
            return (long)vmia_syscall(VNR_UTIMENSAT, vmia_arg(a0), vmia_arg(a1),
                                      ts ? (int64_t)(uintptr_t)kts : 0, vmia_arg(a3), 0, 0);
        }
        case VNR_GETITIMER:
        case VNR_SETITIMER: {
            /* On 32-bit musl (sizeof(time_t) > sizeof(long)), setitimer/getitimer pass long[4]. */
            const long *nv32 = (n == VNR_SETITIMER) ? (const long *)(uintptr_t)a1 : NULL;
            long *ov32 = (n == VNR_SETITIMER) ? (long *)(uintptr_t)a2 : (long *)(uintptr_t)a1;
            int64_t knv[4], kov[4] = {0, 0, 0, 0};
            if (nv32) {
                knv[0] = (int64_t)nv32[0]; knv[1] = (int64_t)nv32[1];
                knv[2] = (int64_t)nv32[2]; knv[3] = (int64_t)nv32[3];
            }
            int64_t r = (n == VNR_SETITIMER)
                ? vmia_syscall(VNR_SETITIMER, a0, nv32 ? (int64_t)(uintptr_t)knv : 0,
                               ov32 ? (int64_t)(uintptr_t)kov : 0, 0, 0, 0)
                : vmia_syscall(VNR_GETITIMER, a0, ov32 ? (int64_t)(uintptr_t)kov : 0, 0, 0, 0, 0);
            if (r == 0 && ov32) {
                ov32[0] = (long)kov[0]; ov32[1] = (long)kov[1];
                ov32[2] = (long)kov[2]; ov32[3] = (long)kov[3];
            }
            return (long)r;
        }
        case VNR_STATFS:
        case VNR_FSTATFS: {
            typedef struct {
                int64_t f_type, f_bsize;
                uint64_t f_blocks, f_bfree, f_bavail, f_files, f_ffree;
                int32_t f_fsid[2];
                int64_t f_namelen, f_frsize, f_flags;
                int64_t f_spare[4];
            } vmia_statfs64_t;
            struct statfs *sf = (struct statfs *)(uintptr_t)a1;
            vmia_statfs64_t ksf = {0};
            int64_t r = vmia_syscall(n, vmia_arg(a0), sf ? (int64_t)(uintptr_t)&ksf : 0, 0, 0, 0, 0);
            if (r == 0 && sf) {
                memset(sf, 0, sizeof(*sf));
                sf->f_type = (unsigned long)ksf.f_type;
                sf->f_bsize = (unsigned long)ksf.f_bsize;
                sf->f_blocks = ksf.f_blocks;
                sf->f_bfree = ksf.f_bfree;
                sf->f_bavail = ksf.f_bavail;
                sf->f_files = ksf.f_files;
                sf->f_ffree = ksf.f_ffree;
                sf->f_fsid.__val[0] = ksf.f_fsid[0];
                sf->f_fsid.__val[1] = ksf.f_fsid[1];
                sf->f_namelen = (unsigned long)ksf.f_namelen;
                sf->f_frsize = (unsigned long)ksf.f_frsize;
                sf->f_flags = (unsigned long)ksf.f_flags;
            }
            return (long)r;
        }
        case VNR_GETRUSAGE: {
            long *ru32 = (long *)(uintptr_t)a1;
            int64_t kru64[18] = {0};
            int64_t r = vmia_syscall(VNR_GETRUSAGE, a0, ru32 ? (int64_t)(uintptr_t)kru64 : 0, 0, 0, 0, 0);
            if (r == 0 && ru32) {
                for (int i = 0; i < 18; ++i) ru32[i] = (long)kru64[i];
            }
            return (long)r;
        }
        case VNR_WAIT4: {
            long *ru32 = (long *)(uintptr_t)a3;
            int64_t kru64[18] = {0};
            int64_t r = vmia_syscall(VNR_WAIT4, a0, vmia_arg(a1), a2,
                                     ru32 ? (int64_t)(uintptr_t)kru64 : 0, 0, 0);
            if (r > 0 && ru32) {
                for (int i = 0; i < 18; ++i) ru32[i] = (long)kru64[i];
            }
            return (long)r;
        }
        case VNR_RT_SIGTIMEDWAIT: {
            const struct timespec *ts = (const struct timespec *)(uintptr_t)a2;
            vmia_ts64_t kts;
            if (ts) { kts.tv_sec = ts->tv_sec; kts.tv_nsec = (int64_t)ts->tv_nsec; }
            siginfo_t *si32 = (siginfo_t *)(uintptr_t)a1;
            /* 64-bit LinuxSigInfo has 4-byte padding at offset 12 (union at 16); 32-bit musl union starts at 12. */
            uint32_t ksi64[32] = {0};
            int64_t r = vmia_syscall(VNR_RT_SIGTIMEDWAIT, vmia_arg(a0),
                                     si32 ? (int64_t)(uintptr_t)ksi64 : 0,
                                     ts ? (int64_t)(uintptr_t)&kts : 0, (int64_t)(uint32_t)a3, 0, 0);
            if (r > 0 && si32) {
                memset(si32, 0, sizeof(*si32));
                si32->si_signo = (int)ksi64[0];
                si32->si_errno = (int)ksi64[1];
                si32->si_code = (int)ksi64[2];
                si32->si_pid = (pid_t)ksi64[4];
                si32->si_uid = (uid_t)ksi64[5];
                si32->si_status = (int)ksi64[6];
            }
            return (long)r;
        }
        default:
            return (long)vmia_syscall(n, vmia_arg(a0), vmia_arg(a1), vmia_arg(a2),
                                      vmia_arg(a3), vmia_arg(a4), vmia_arg(a5));
    }
}

/* ---- Dynamic linking (dlopen / dlsym / dlclose / dlerror / dladdr) ---- */
static char g_dlerror_buf[256];
static int g_dlerror_pending = 0;

void *dlopen(const char *filename, int flags) {
    g_dlerror_buf[0] = '\0';
    g_dlerror_pending = 0;
    int64_t r = vmia_syscall(VNR_VMIA_DLOPEN, (int64_t)(uintptr_t)filename, flags,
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
    int64_t r = vmia_syscall(VNR_VMIA_DLSYM, (int64_t)(uintptr_t)handle, (int64_t)(uintptr_t)symbol,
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
    int64_t r = vmia_syscall(VNR_VMIA_DLCLOSE, (int64_t)(uintptr_t)handle, 0, 0, 0, 0, 0);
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

/* ---- musl thread-area & entry point (_start -> __libc_start_main) ---- */
int __set_thread_area(void *p) {
    __vmia_tp = (uintptr_t)p;
    return 0;
}

__attribute__((export_name("__vmia_get_tp")))
uint32_t __vmia_get_tp(void) {
    return (uint32_t)__vmia_tp;
}

__attribute__((export_name("__vmia_set_tp")))
void __vmia_set_tp(uint32_t tp) {
    __vmia_tp = (uintptr_t)tp;
}

__attribute__((export_name("__vmia_thread_entry")))
void __vmia_thread_entry(uint32_t fn_ptr, uint32_t arg_ptr, uint32_t newtls) {
    __vmia_tp = (uintptr_t)newtls;
    int (*fn)(void *) = (int (*)(void *))(uintptr_t)fn_ptr;
    int rc = fn ? fn((void *)(uintptr_t)arg_ptr) : 0;
    __vmia_musl_syscall(93 /* NR_EXIT */, rc, 0, 0, 0, 0, 0);
}

int __clone(int (*func)(void *), void *stack, int flags, void *arg, ...) {
    if (flags & 0x00010000 /* CLONE_THREAD */) {
        va_list ap;
        va_start(ap, arg);
        int *ptid = va_arg(ap, int *);
        void *newtls = va_arg(ap, void *);
        int *ctid = va_arg(ap, int *);
        va_end(ap);
        long mbuf = __vmia_musl_syscall(VNR_MMAP, 0, 65536, 3 /* PROT_READ|PROT_WRITE */,
                                        0x22 /* MAP_PRIVATE|MAP_ANONYMOUS */, -1, 0);
        if (mbuf < 0 && mbuf > -4096) return (int)mbuf;
        uint32_t *hdr = (uint32_t *)(uintptr_t)mbuf;
        hdr[0] = 0; hdr[1] = 0; hdr[2] = 0; hdr[3] = 0; hdr[4] = 0;
        hdr[5] = (flags & 0x00200000 /* CLONE_CHILD_CLEARTID */) ? (uint32_t)(uintptr_t)ctid : 0;
        uintptr_t stack_top = ((uintptr_t)stack) & ~(uintptr_t)15;
        long tid = __vmia_musl_syscall(220 /* NR_CLONE */, (long)flags, (long)stack_top,
                                       (long)(uintptr_t)func, (long)(uintptr_t)arg,
                                       mbuf, (long)(uintptr_t)newtls);
        if (tid > 0) {
            if ((flags & 0x00100000 /* CLONE_PARENT_SETTID */) && ptid) *ptid = (int)tid;
            if ((flags & 0x01000000 /* CLONE_CHILD_SETTID */) && ctid) *ctid = (int)tid;
        }
        return (int)tid;
    }
    if ((flags & 0x00000100 /* CLONE_VM */) && !(flags & 0x00004000 /* CLONE_VFORK */)) {
        return -ENOSYS;
    }
    long pid = __vmia_musl_syscall(220 /* NR_CLONE */, flags & 0xff, 0, 0, 0, 0, 0);
    if (pid == 0) {
        int rc = func(arg);
        __vmia_musl_syscall(94 /* NR_EXIT_GROUP */, rc, 0, 0, 0, 0, 0);
        __builtin_unreachable();
    }
    return (int)pid;
}

void __unmapself(void *base, size_t size) {
    if (base && size) {
        __vmia_musl_syscall(VNR_MUNMAP, (long)(uintptr_t)base, (long)size, 0, 0, 0, 0);
    }
    __vmia_musl_syscall(93 /* NR_EXIT */, 0, 0, 0, 0, 0, 0);
    __builtin_unreachable();
}

void __restore(void) {}
void __restore_rt(void) {}
const char __cp_begin[1] = {0}, __cp_end[1] = {0}, __cp_cancel[1] = {0};

long __syscall_cp_asm(volatile int *cancel, long nr, long a0, long a1, long a2, long a3, long a4, long a5) {
    (void)cancel;
    return __vmia_musl_syscall(nr, a0, a1, a2, a3, a4, a5);
}

/* ---- Wasm EH setjmp / longjmp / sigsetjmp / siglongjmp ---- */
typedef struct {
    void *func_invocation_id;
    uint32_t label;
} vmia_wasm_jmp_buf_t;

typedef struct {
    void *env;
    int val;
} vmia_wasm_longjmp_args_t;

static vmia_wasm_longjmp_args_t g_vmia_lj_args;

void __wasm_setjmp(void *env, uint32_t label, void *func_invocation_id) {
    vmia_wasm_jmp_buf_t *b = (vmia_wasm_jmp_buf_t *)env;
    b->func_invocation_id = func_invocation_id;
    b->label = label;
}

uint32_t __wasm_setjmp_test(void *env, void *func_invocation_id) {
    vmia_wasm_jmp_buf_t *b = (vmia_wasm_jmp_buf_t *)env;
    return (b->func_invocation_id == func_invocation_id) ? b->label : 0;
}

void __wasm_longjmp(void *env, int val) {
    g_vmia_lj_args.env = env;
    g_vmia_lj_args.val = (val == 0) ? 1 : val;
    __builtin_wasm_throw(1, &g_vmia_lj_args);
}

void *__vmia_sigsetjmp_save(void *env_raw, int savesigs) {
    struct __jmp_buf_tag *jb = (struct __jmp_buf_tag *)env_raw;
    if (savesigs) {
        jb->__fl = 1;
        (void)vmia_syscall(VNR_RT_SIGPROCMASK, SIG_SETMASK, 0, (int64_t)(uintptr_t)jb->__ss, 8, 0, 0);
    } else {
        jb->__fl = 0;
    }
    return env_raw;
}

void siglongjmp(sigjmp_buf env, int val) {
    if (env[0].__fl) {
        (void)vmia_syscall(VNR_RT_SIGPROCMASK, SIG_SETMASK, (int64_t)(uintptr_t)env[0].__ss, 0, 8, 0, 0);
    }
    __wasm_longjmp(env, val);
    __builtin_unreachable();
}

/* Fallback symbols for indirect/non-lowered references (direct calls are lowered by LLVM -wasm-enable-sjlj) */
int setjmp(jmp_buf env) { (void)env; return 0; }
int _setjmp(jmp_buf env) { (void)env; return 0; }
void longjmp(jmp_buf env, int val) { __wasm_longjmp(env, val); __builtin_unreachable(); }
void _longjmp(jmp_buf env, int val) { __wasm_longjmp(env, val); __builtin_unreachable(); }

__attribute__((__weak__)) extern int __main_argc_argv(int argc, char **argv);
__attribute__((__weak__)) extern int main(int argc, char **argv);
__attribute__((__weak__)) extern void __wasm_call_ctors(void);
extern void __init_libc(char **envp, char *pn);
extern void exit(int status) __attribute__((noreturn));

static int g_vmia_ctors_ran = 0;
static int g_vmia_libc_inited = 0;
static size_t g_start_argc = 0;
static char **g_start_argv = NULL;

static char g_start_argv_buf[32768];
static char g_start_env_buf[32768];
static uintptr_t g_start_stack[1024];

static size_t vmia_read_proc_file(const char *path, char *buf, size_t cap) {
    int64_t fd = vmia_syscall(VNR_OPENAT, -100 /* AT_FDCWD */, (int64_t)(uintptr_t)path, 0, 0, 0, 0);
    if (fd < 0) return 0;
    size_t total = 0;
    while (total + 1 < cap) {
        int64_t n = vmia_syscall(VNR_READ, fd, (int64_t)(uintptr_t)(buf + total),
                                 (int64_t)(cap - 1 - total), 0, 0, 0);
        if (n <= 0) break;
        total += (size_t)n;
    }
    (void)vmia_syscall(VNR_CLOSE, fd, 0, 0, 0, 0, 0);
    buf[total] = '\0';
    return total;
}

static void __vmia_init_libc_once(void) {
    if (g_vmia_libc_inited) return;
    g_vmia_libc_inited = 1;
    size_t sp = 1; /* g_start_stack[0] = argc */
    size_t alen = vmia_read_proc_file("/proc/self/cmdline", g_start_argv_buf, sizeof(g_start_argv_buf));
    size_t argc = 0;
    if (alen == 0) {
        g_start_stack[sp++] = (uintptr_t)"guest.wasm";
        argc = 1;
    } else {
        size_t i = 0;
        while (i < alen && sp < 500) {
            g_start_stack[sp++] = (uintptr_t)&g_start_argv_buf[i];
            ++argc;
            while (i < alen && g_start_argv_buf[i] != '\0') ++i;
            ++i;
        }
    }
    g_start_stack[0] = argc;
    g_start_stack[sp++] = 0; /* argv[argc] = NULL */

    size_t elen = vmia_read_proc_file("/proc/self/environ", g_start_env_buf, sizeof(g_start_env_buf));
    size_t env_count = 0;
    if (elen > 0) {
        size_t i = 0;
        while (i < elen && sp < 980) {
            if (g_start_env_buf[i] != '\0') {
                g_start_stack[sp++] = (uintptr_t)&g_start_env_buf[i];
                ++env_count;
                while (i < elen && g_start_env_buf[i] != '\0') ++i;
            }
            ++i;
        }
    }
    if (env_count == 0) {
        g_start_stack[sp++] = (uintptr_t)"HOME=/root";
        g_start_stack[sp++] = (uintptr_t)"PATH=/usr/local/bin:/usr/bin:/bin";
        g_start_stack[sp++] = (uintptr_t)"TERM=xterm-256color";
        if (vmia_syscall(48 /* SYS_faccessat */, -100 /* AT_FDCWD */, (int64_t)(uintptr_t)"/run/vmia/wayland-0", 0, 0, 0, 0) == 0) {
            g_start_stack[sp++] = (uintptr_t)"XDG_RUNTIME_DIR=/run/vmia";
            g_start_stack[sp++] = (uintptr_t)"WAYLAND_DISPLAY=wayland-0";
            if (vmia_syscall(48 /* SYS_faccessat */, -100, (int64_t)(uintptr_t)"/etc/fonts/fonts.conf", 0, 0, 0, 0) == 0)
                g_start_stack[sp++] = (uintptr_t)"FONTCONFIG_FILE=/etc/fonts/fonts.conf";
        }
    }
    g_start_stack[sp++] = 0; /* envp[envc] = NULL */
    /* Minimal ELF auxv: AT_PAGESZ (6) = 4096, AT_NULL (0) = 0 */
    g_start_stack[sp++] = 6;
    g_start_stack[sp++] = 4096;
    g_start_stack[sp++] = 0;
    g_start_stack[sp++] = 0;

    g_start_argc = argc;
    g_start_argv = (char **)&g_start_stack[1];
    char **envp = (char **)&g_start_stack[1 + argc + 1];
    __init_libc(envp, g_start_argv[0]);
}

__attribute__((__constructor__(101))) static void __vmia_ctor_sentinel(void) {
    g_vmia_ctors_ran = 1;
    __vmia_init_libc_once();
}

void _start(void) {
    __vmia_init_libc_once();
    if (!g_vmia_ctors_ran && __wasm_call_ctors) __wasm_call_ctors();
    int rc = __main_argc_argv ? __main_argc_argv((int)g_start_argc, g_start_argv)
           : main ? main((int)g_start_argc, g_start_argv) : 0;
    exit(rc);
}

/* ---- Standard C/POSIX functions moved out of Zig's musl/src into Zig lib/c ---- */
/* Marked weak so full upstream musl-1.2.5 strong definitions win when present. */
__attribute__((__weak__)) int abs(int a) { return a > 0 ? a : -a; }
__attribute__((__weak__)) long labs(long a) { return a > 0 ? a : -a; }
__attribute__((__weak__)) long long llabs(long long a) { return a > 0 ? a : -a; }
__attribute__((__weak__)) intmax_t imaxabs(intmax_t a) { return a > 0 ? a : -a; }

__attribute__((__weak__)) void bzero(void *s, size_t n) {
    memset(s, 0, n);
}

static inline int vmia_tolower_ascii(int c) {
    return (c >= 'A' && c <= 'Z') ? (c | 32) : c;
}

__attribute__((__weak__)) int strcasecmp(const char *_l, const char *_r) {
    const unsigned char *l = (const unsigned char *)_l;
    const unsigned char *r = (const unsigned char *)_r;
    for (; *l && *r && (*l == *r || vmia_tolower_ascii(*l) == vmia_tolower_ascii(*r)); l++, r++) {}
    return vmia_tolower_ascii(*l) - vmia_tolower_ascii(*r);
}

__attribute__((__weak__)) int strncasecmp(const char *_l, const char *_r, size_t n) {
    const unsigned char *l = (const unsigned char *)_l;
    const unsigned char *r = (const unsigned char *)_r;
    if (!n--) return 0;
    for (; *l && *r && n && (*l == *r || vmia_tolower_ascii(*l) == vmia_tolower_ascii(*r)); l++, r++, n--) {}
    return vmia_tolower_ascii(*l) - vmia_tolower_ascii(*r);
}

__attribute__((__weak__)) int __strcasecmp_l(const char *l, const char *r, locale_t loc) {
    (void)loc;
    return strcasecmp(l, r);
}

__attribute__((__weak__)) int __strncasecmp_l(const char *l, const char *r, size_t n, locale_t loc) {
    (void)loc;
    return strncasecmp(l, r, n);
}

weak_alias(__strcasecmp_l, strcasecmp_l);
weak_alias(__strncasecmp_l, strncasecmp_l);
