// Darwin BSD filesystem, attrlist, statfs, extended-security, and ioctl translation.
// Split from personality/darwin/syscall.c (shared internal helpers in personality/darwin/internal.h).

#include "personality/darwin/internal.h"
#include "core/fs/ino_path_table.h"
#include "abi/darwin/codesign.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
#include "personality/darwin/devices.h"
#include "personality/darwin/ptable.h"
#include "core/linux_errno.h"
#include "core/fd/sys_file.h"
#include "core/fs/dcache.h"
#include "core/fs/overlayfs.h"
#include "core/fs/tmpfs.h"
#include "core/instance/instance.h"
#include "core/net/identity.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/task.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Simulator dyld shared cache (dyld_sim_shared_cache_*) inode harmonizer:
// On iOS Simulator runtimes copied onto non-APFS filesystems (Linux/Android ext4),
// the loose system dylibs keep their original mtime but get new ext4 inodes.
// dyld_sim stats each on-disk path and compares (mtime, inode) against the
// dyld_cache_image_info table; a mismatch causes dyld_sim to reject the shared
// cache and load/rebase 500+ loose dylibs from disk per process (5s+ CPU and
// 75-525 MB Private_Dirty per process). When an unmodified file's mtime matches
// the cache entry exactly, returning the cache's recorded inode restores 100%
// shared-cache hits while still allowing modified overrides (different mtime)
// such as MTLSimDriver to override the cache cleanly.
typedef struct {
    uint64_t hash;
    uint64_t mtime;
    uint64_t ino;
    uint32_t path_off;
} DarwinSimCacheEntry;

static struct {
    _Atomic int state; // 0 = empty, 1 = loading, 2 = ready
    uint32_t mask;
    DarwinSimCacheEntry *slots;
    char *paths;
    size_t paths_size;
} darwin_sim_cache;

static uint64_t darwin_sim_cache_hash(const char *s) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= (uint64_t)*p;
        h *= UINT64_C(1099511628211);
    }
    return h ? h : 1u;
}

static int darwin_sim_cache_pread_all(const GuestFdResource *res, void *buf, size_t len, int64_t off) {
    uint8_t *out = (uint8_t *)buf;
    size_t done = 0;
    while (done < len) {
        int64_t got = res->ops->pread(res->metadata, out + done, len - done, off + (int64_t)done);
        if (got <= 0) return -1;
        done += (size_t)got;
    }
    return 0;
}

static void darwin_sim_cache_maybe_load(KernelTask *task, int fd, uint64_t path_addr) {
    if (atomic_load_explicit(&darwin_sim_cache.state, memory_order_acquire) != 0) return;
    if (!path_addr) return;
    char path[DARWIN_PATH_MAX];
    if (guest_copy_string(task->process->memory, path_addr, path, sizeof(path))) return;
    const char *base = strstr(path, "dyld_sim_shared_cache_");
    if (!base) return;
    // Only parse the primary cache file (skip .01, .02, .symbols, .map subcaches).
    if (strchr(base, '.') != NULL) return;
    int expected = 0;
    if (!atomic_compare_exchange_strong_explicit(&darwin_sim_cache.state, &expected, 1,
                                                 memory_order_acq_rel, memory_order_acquire))
        return;

    GuestFileDescription *file = guest_fd_acquire(task->process->files->table, fd);
    if (!file) {
        atomic_store_explicit(&darwin_sim_cache.state, 0, memory_order_release);
        return;
    }
    const GuestFdResource *res = guest_file_resource(file);
    int loaded = 0;
    if (res && res->ops && res->ops->pread) {
        uint8_t hdr[512];
        if (darwin_sim_cache_pread_all(res, hdr, sizeof(hdr), 0) == 0 &&
            memcmp(hdr, "dyld_v1   ", 10) == 0) {
            uint32_t old_off = 0, old_cnt = 0, new_off = 0, new_cnt = 0;
            memcpy(&old_off, hdr + 24, 4);
            memcpy(&old_cnt, hdr + 28, 4);
            memcpy(&new_off, hdr + 0x1c0, 4);
            memcpy(&new_cnt, hdr + 0x1c4, 4);
            uint32_t img_off = new_cnt ? new_off : old_off;
            uint32_t img_cnt = new_cnt ? new_cnt : old_cnt;
            if (img_cnt > 0 && img_cnt <= 32768u && img_off >= 64u) {
                size_t raw_bytes = (size_t)img_cnt * 32u;
                uint8_t *raw = (uint8_t *)malloc(raw_bytes);
                if (raw && darwin_sim_cache_pread_all(res, raw, raw_bytes, (int64_t)img_off) == 0) {
                    uint32_t min_p = UINT32_MAX, max_p = 0;
                    for (uint32_t i = 0; i < img_cnt; ++i) {
                        uint32_t poff = 0;
                        memcpy(&poff, raw + (size_t)i * 32u + 24u, 4);
                        if (poff < min_p) min_p = poff;
                        if (poff > max_p) max_p = poff;
                    }
                    if (min_p < max_p && (uint64_t)(max_p - min_p) + 512u <= (8u << 20)) {
                        size_t blob_sz = (size_t)(max_p - min_p) + 512u;
                        char *blob = (char *)malloc(blob_sz + 1u);
                        if (blob) {
                            // Read up to blob_sz (tail may stop at file end, so allow short tail read).
                            size_t got_tot = 0;
                            while (got_tot < blob_sz) {
                                int64_t g = res->ops->pread(res->metadata, blob + got_tot,
                                                           blob_sz - got_tot, (int64_t)min_p + (int64_t)got_tot);
                                if (g <= 0) break;
                                got_tot += (size_t)g;
                            }
                            blob[got_tot] = '\0';
                            uint32_t cap = 16u;
                            while (cap < img_cnt * 2u) cap <<= 1;
                            DarwinSimCacheEntry *slots = (DarwinSimCacheEntry *)calloc(cap, sizeof(*slots));
                            if (slots && got_tot > (size_t)(max_p - min_p)) {
                                uint32_t mask = cap - 1u;
                                for (uint32_t i = 0; i < img_cnt; ++i) {
                                    uint64_t mtime = 0, ino = 0;
                                    uint32_t poff = 0;
                                    memcpy(&mtime, raw + (size_t)i * 32u + 8u, 8);
                                    memcpy(&ino, raw + (size_t)i * 32u + 16u, 8);
                                    memcpy(&poff, raw + (size_t)i * 32u + 24u, 4);
                                    if (!mtime || !ino || poff < min_p || (size_t)(poff - min_p) >= got_tot)
                                        continue;
                                    uint32_t rel = poff - min_p;
                                    const char *p = blob + rel;
                                    if (p[0] != '/') continue;
                                    uint64_t h = darwin_sim_cache_hash(p);
                                    uint32_t idx = (uint32_t)h & mask;
                                    while (slots[idx].hash != 0) idx = (idx + 1u) & mask;
                                    slots[idx] = (DarwinSimCacheEntry){
                                        .hash = h, .mtime = mtime, .ino = ino, .path_off = rel,
                                    };
                                }
                                darwin_sim_cache.slots = slots;
                                darwin_sim_cache.mask = mask;
                                darwin_sim_cache.paths = blob;
                                darwin_sim_cache.paths_size = got_tot;
                                loaded = 1;
                            } else {
                                free(slots);
                                free(blob);
                            }
                        }
                    }
                }
                free(raw);
            }
        }
    }
    guest_file_release(file);
    atomic_store_explicit(&darwin_sim_cache.state, loaded ? 2 : 0, memory_order_release);
}

static void darwin_sim_cache_harmonize_ino(const char *path, KernelStat *st) {
    if (atomic_load_explicit(&darwin_sim_cache.state, memory_order_acquire) != 2) return;
    if (!path || path[0] != '/' || (st->mode & 0170000u) != 0100000u) return;
    while (path[0] == '/' && path[1] == '/') ++path;
    uint64_t h = darwin_sim_cache_hash(path);
    uint32_t idx = (uint32_t)h & darwin_sim_cache.mask;
    while (darwin_sim_cache.slots[idx].hash != 0) {
        const DarwinSimCacheEntry *e = &darwin_sim_cache.slots[idx];
        if (e->hash == h && strcmp(darwin_sim_cache.paths + e->path_off, path) == 0) {
            if ((uint64_t)st->mtime.sec == e->mtime) st->ino = e->ino;
            return;
        }
        idx = (idx + 1u) & darwin_sim_cache.mask;
    }
}

static const struct { uint64_t darwin, common; } darwin_file_flags[] = {
    {DARWIN_O_NONBLOCK, KOPEN_NONBLOCK}, {DARWIN_O_APPEND, KOPEN_APPEND},
    {DARWIN_O_NOCTTY, KOPEN_NOCTTY}, {DARWIN_O_CREAT, KOPEN_CREAT}, {DARWIN_O_TRUNC, KOPEN_TRUNC},
    {DARWIN_O_EXCL, KOPEN_EXCL}, {DARWIN_O_NOFOLLOW, KOPEN_NOFOLLOW},
    {DARWIN_O_DIRECTORY, KOPEN_DIRECTORY}, {DARWIN_O_CLOEXEC, KOPEN_CLOEXEC},
    {DARWIN_O_EVTONLY, KOPEN_PATH},
    {0x00000080u, 0}, {0x00400000u, 0}, // O_SYNC, O_DSYNC
    {0x00200000u, KOPEN_NOFOLLOW}, // O_SYMLINK
    {0x08000000u, 0}, // macOS 26 SQLite open flag (O_DP_GETRAWUNENCRYPTED / O_CLOFORK)
};

int darwin_open_flags(uint64_t guest, uint64_t *common) {
    *common = guest & DARWIN_O_ACCMODE;
    guest &= ~(uint64_t)DARWIN_O_ACCMODE;
    for (size_t i = 0; i < sizeof(darwin_file_flags) / sizeof(darwin_file_flags[0]); ++i) {
        if (guest & darwin_file_flags[i].darwin) *common |= darwin_file_flags[i].common;
        guest &= ~darwin_file_flags[i].darwin;
    }
    return guest ? -LINUX_EINVAL : 0;
}

static int64_t darwin_open_fsevents(KernelTask *task, uint64_t open_flags) {
    if (!(task->process->files ? task->process->files->table : NULL) || !task->process->instance) return -LINUX_ENOENT;
    int fds[2] = {-1, -1};
    uint64_t pflags = (open_flags & DARWIN_O_CLOEXEC ? KOPEN_CLOEXEC : 0) |
                      (open_flags & DARWIN_O_NONBLOCK ? KOPEN_NONBLOCK : 0);
    int error = kernel_shared_pipe_create(task->process->instance, (task->process->files ? task->process->files->table : NULL), pflags, 0, 0, fds);
    if (error) return error;
    // Keep the write end referenced outside the guest FD table so read()/kevent() blocks
    // cleanly without EOF or busy-spinning (just like an idle /dev/fsevents stream).
    GuestFileDescription *wfile = guest_fd_file((task->process->files ? task->process->files->table : NULL), fds[1]);
    if (wfile) guest_file_retain(wfile);
    guest_fd_close((task->process->files ? task->process->files->table : NULL), fds[1]);
    return fds[0];
}

// Auto-growing inode -> absolute path table for fsgetpath on hosts without a native kernel call.
struct DarwinOpenedPaths {
    KernelInoPathTable table;
};

static struct DarwinOpenedPaths *opened_paths(DarwinAbiState *state) {
    struct DarwinOpenedPaths *paths = __atomic_load_n(&state->opened_paths, __ATOMIC_ACQUIRE);
    if (paths) return paths;
    struct DarwinOpenedPaths *made = calloc(1, sizeof(*made));
    if (!made) return NULL;
    kernel_ino_path_table_init(&made->table);
    if (__atomic_compare_exchange_n(&state->opened_paths, &paths, made, 0, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return made;
    kernel_ino_path_table_destroy(&made->table);
    free(made);
    return paths;
}

void darwin_opened_paths_destroy(struct DarwinOpenedPaths *paths) {
    if (!paths) return;
    kernel_ino_path_table_destroy(&paths->table);
    free(paths);
}

static int file_number(const GuestFileDescription *file, uint64_t *number) {
    KernelStat status = {0};
    int error = kernel_file_stat(file, &status);
    *number = (status.file_flags & KERNEL_FILE_BACKING_ID) ? status.backing_ino : status.ino;
    return error;
}

// The number of the file at `fd`, and its absolute path ("" when it has none) in `path`
// (KERNEL_PATH_MAX bytes). -1: no file there, or none with a number.
static int describe_opened(KernelTask *task, int fd, uint64_t *number, char *path) {
    // Held: another thread may close the descriptor meanwhile.
    GuestFileDescription *file = guest_fd_acquire(kernel_process_fds(task->process), fd);
    if (!file) return -1;
    if (kernel_files_describe_file(task->process->files, guest_file_resource(file), path, KERNEL_PATH_MAX) ||
        path[0] != '/')
        path[0] = '\0';
    int error = file_number(file, number);
    guest_file_release(file);
    return error || !*number ? -1 : 0;
}

// Remembers the absolute path of `fd`, for fsgetpath (which maps an inode number back to a path): the
// file's own, or the one at guest address `address` when the file has none.
static void remember_opened(KernelTask *task, int fd, uint64_t address) {
    char path[KERNEL_PATH_MAX];
    uint64_t number;
    if (describe_opened(task, fd, &number, path)) return;
    if (!path[0] && (guest_copy_string(task->process->memory, address, path, sizeof(path)) || path[0] != '/')) return;
    struct DarwinOpenedPaths *paths = opened_paths(kernel_darwin_state(task->process));
    if (paths) kernel_ino_path_table_put(&paths->table, number, path);
}

// fsgetpath(buf, bufsize, fsid, objid): the bytes of the path, its NUL with them.
int64_t darwin_fsgetpath(KernelTask *task, const DarwinHost *darwin, const uint64_t args[8]) {
    const GuestMemory *memory = task->process->memory;
    int32_t fsid[2];
    char path[KERNEL_PATH_MAX];
    if (!args[0] || !args[1] || !args[2]) return -LINUX_EINVAL;
    if (guest_copy_in(memory, args[2], fsid, sizeof(fsid))) return -LINUX_EFAULT;
    size_t capacity = args[1] > sizeof(path) ? sizeof(path) : (size_t)args[1];
    int64_t size = -LINUX_ENOENT;
    if (darwin->fsgetpath) {
        size = darwin->fsgetpath(fsid[0], fsid[1], args[3], path, capacity);
    } else {
        struct DarwinOpenedPaths *paths = __atomic_load_n(&kernel_darwin_state(task->process)->opened_paths, __ATOMIC_ACQUIRE);
        if (paths) {
            int64_t got = kernel_ino_path_table_get(&paths->table, args[3], path, capacity);
            if (got > 0) size = got;
            else if (got < 0) size = -LINUX_ERANGE;
        }
        // Not opened by a path here, but open: inherited, or received.
        const GuestFdTable *table = kernel_process_fds(task->process);
        for (int fd = guest_fd_next(table, 0); size == -LINUX_ENOENT && fd >= 0; fd = guest_fd_next(table, fd + 1)) {
            uint64_t number;
            if (describe_opened(task, fd, &number, path) || number != args[3] || !path[0]) continue;
            size_t length = strlen(path) + 1;
            size = length > capacity ? -LINUX_ERANGE : (int64_t)length;
        }
    }
    if (size > 0 && guest_copy_out(memory, args[0], path, (size_t)size)) return -LINUX_EFAULT;
    return size;
}

static int64_t open_file(KernelTask *task, GuestSyscall *call, uint64_t guard, unsigned guard_flags) {
    if (!guard && call->args[1]) {
        const GuestMemory *memory = task->process->memory;
        const unsigned char *span = guest_memory_span(memory, call->args[1], sizeof("/dev/fsevents"));
        if (span) {
            if (span[0] == '/' && span[1] == 'd' && !memcmp(span, "/dev/fsevents", sizeof("/dev/fsevents")))
                return darwin_open_fsevents(task, call->args[2]);
        } else {
            char fast_path[32];
            if (!guest_copy_string(memory, call->args[1], fast_path, sizeof(fast_path)) &&
                !strcmp(fast_path, "/dev/fsevents"))
                return darwin_open_fsevents(task, call->args[2]);
        }
    }
    enum { DARWIN_O_SHLOCK = 0x10, DARWIN_O_EXLOCK = 0x20, DARWIN_O_NONBLOCK = 0x04 };
    unsigned flags = 0;
    const uint64_t lock_flags = call->args[2] & (DARWIN_O_SHLOCK | DARWIN_O_EXLOCK);
    const int lock_nb = (call->args[2] & DARWIN_O_NONBLOCK) != 0;
    if (lock_flags) call->args[2] &= ~(uint64_t)(DARWIN_O_SHLOCK | DARWIN_O_EXLOCK);
    if (call->args[2] & DARWIN_O_NOFOLLOW_ANY) {
        flags = KERNEL_PATH_NO_SYMLINKS;
        call->args[2] &= ~(uint64_t)DARWIN_O_NOFOLLOW_ANY;
        if (call->args[2] & DARWIN_O_NOFOLLOW) return -LINUX_EINVAL;
    }
    if (call->args[2] & DARWIN_O_EXEC) {
        const uint64_t open_flags = call->args[2];
        if (!(open_flags & DARWIN_O_DIRECTORY)) return -LINUX_EOPNOTSUPP;
        if (open_flags & (DARWIN_O_ACCMODE | DARWIN_O_CREAT | DARWIN_O_TRUNC | DARWIN_O_EVTONLY))
            return -LINUX_EINVAL;
        flags |= KERNEL_OPEN_SEARCH;
        call->args[2] = (open_flags & ~DARWIN_O_EXEC) | DARWIN_O_EVTONLY;
    }
    int error = darwin_open_flags(call->args[2], &call->args[2]);
    if (error) return error;
    int64_t fd;
    if (guard || flags) {
        fd = guard ? kernel_files_openat_guarded(task->process->files, task->process->memory, call->args,
                                                 flags, guard, guard_flags)
                   : kernel_files_openat(task->process->files, task->process->memory, call->args, flags);
    } else {
        call->number = 56;
        fd = kernel_darwin_linux_syscall(task, call).value;
    }
    if (fd >= 0 && lock_flags) {
        uint64_t op = ((lock_flags & DARWIN_O_EXLOCK) ? 2u : 1u) | (lock_nb ? 4u : 0u);
        GuestSyscall flock_call = {.number = 32, .args = {(uint64_t)fd, op}};
        int64_t lerr = kernel_darwin_linux_syscall(task, &flock_call).value;
        if (lerr < 0) {
            GuestSyscall close_call = {.number = 57, .args = {(uint64_t)fd}};
            (void)kernel_darwin_linux_syscall(task, &close_call);
            return lerr;
        }
    }
    return fd;
}

int64_t darwin_open(KernelTask *task, const DarwinHost *darwin, GuestSyscall *call, uint64_t guard, unsigned guard_flags) {
    uint64_t path = call->args[1];
    int64_t fd = open_file(task, call, guard, guard_flags);
    if (fd >= 0) {
        if (!darwin->fsgetpath) remember_opened(task, (int)fd, path);
        darwin_sim_cache_maybe_load(task, (int)fd, path);
    }
    return fd;
}

int64_t darwin_file_status(KernelTask *task, GuestSyscall *call) {
    call->number = 25;
    int64_t common = kernel_darwin_linux_syscall(task, call).value;
    if (common < 0) return common;
    uint64_t guest = (uint64_t)common & KOPEN_ACCMODE;
    for (size_t i = 0; i < sizeof(darwin_file_flags) / sizeof(darwin_file_flags[0]); ++i)
        if ((uint64_t)common & darwin_file_flags[i].common) guest |= darwin_file_flags[i].darwin;
    return (int64_t)(guest & ~DARWIN_O_CLOEXEC);
}

typedef struct {
    uint32_t input, output, control, local;
    uint8_t line;
    uint8_t cc[19];
} LinuxTermiosAbi;
_Static_assert(sizeof(LinuxTermiosAbi) == 36, "Linux struct termios is 36 bytes");

enum {
    LTTY_IGNBRK = 01, LTTY_ISTRIP = 040, LTTY_INLCR = 0100, LTTY_IGNCR = 0200, LTTY_ICRNL = 0400,
    LTTY_IXON = 02000, LTTY_IXANY = 04000, LTTY_IXOFF = 010000, LTTY_IUTF8 = 040000,
    LTTY_OPOST = 01, LTTY_ONLCR = 04, LTTY_OCRNL = 010, LTTY_ONOCR = 020, LTTY_ONLRET = 040,
    LTTY_TABDLY = 014000, LTTY_XTABS = 014000,
    LTTY_B38400 = 017, LTTY_CS8 = 060, LTTY_CREAD = 0200, LTTY_HUPCL = 02000,
    LTTY_ISIG = 01, LTTY_ICANON = 02, LTTY_ECHO = 010, LTTY_ECHOE = 020, LTTY_ECHOK = 040, LTTY_ECHONL = 0100,
    LTTY_NOFLSH = 0200, LTTY_TOSTOP = 0400, LTTY_ECHOCTL = 01000, LTTY_ECHOPRT = 02000, LTTY_ECHOKE = 04000,
    LTTY_IEXTEN = 0100000,
    LTTY_VINTR = 0, LTTY_VQUIT = 1, LTTY_VERASE = 2, LTTY_VKILL = 3, LTTY_VEOF = 4, LTTY_VTIME = 5, LTTY_VMIN = 6,
    LTTY_VSTART = 8, LTTY_VSTOP = 9, LTTY_VSUSP = 10, LTTY_VEOL = 11, LTTY_VREPRINT = 12, LTTY_VWERASE = 14,
    LTTY_VLNEXT = 15, LTTY_VEOL2 = 16,
};

typedef struct {
    uint64_t c_iflag, c_oflag, c_cflag, c_lflag;
    uint8_t c_cc[20];
    uint8_t pad[4];
    uint64_t c_ispeed, c_ospeed;
} DarwinTermios;
_Static_assert(sizeof(DarwinTermios) == 72, "Darwin arm64 struct termios is 72 bytes");

typedef struct { uint32_t linux_bit, darwin_bit; } DarwinBitPair;

static const DarwinBitPair darwin_termios_iflags[] = {
    {LTTY_IGNBRK, 0x1u}, {LTTY_ISTRIP, 0x20u}, {LTTY_INLCR, 0x40u}, {LTTY_IGNCR, 0x80u},
    {LTTY_ICRNL, 0x100u}, {LTTY_IXON, 0x200u}, {LTTY_IXOFF, 0x400u}, {LTTY_IXANY, 0x800u}, {LTTY_IUTF8, 0x4000u},
};
static const DarwinBitPair darwin_termios_oflags[] = {
    {LTTY_OPOST, 0x1u}, {LTTY_ONLCR, 0x2u}, {LTTY_OCRNL, 0x10u}, {LTTY_ONOCR, 0x20u}, {LTTY_ONLRET, 0x40u},
};
static const DarwinBitPair darwin_termios_lflags[] = {
    {LTTY_ECHOKE, 0x1u}, {LTTY_ECHOE, 0x2u}, {LTTY_ECHOK, 0x4u}, {LTTY_ECHO, 0x8u},
    {LTTY_ECHONL, 0x10u}, {LTTY_ECHOPRT, 0x20u}, {LTTY_ECHOCTL, 0x40u}, {LTTY_ISIG, 0x80u},
    {LTTY_ICANON, 0x100u}, {LTTY_IEXTEN, 0x400u}, {LTTY_TOSTOP, 0x400000u}, {LTTY_NOFLSH, 0x80000000u},
};
static const struct { uint8_t linux_idx, darwin_idx; } darwin_termios_cc[] = {
    {LTTY_VEOF, 0}, {LTTY_VEOL, 1}, {LTTY_VEOL2, 2}, {LTTY_VERASE, 3}, {LTTY_VWERASE, 4},
    {LTTY_VKILL, 5}, {LTTY_VREPRINT, 6}, {LTTY_VINTR, 8}, {LTTY_VQUIT, 9}, {LTTY_VSUSP, 10},
    {LTTY_VSTART, 12}, {LTTY_VSTOP, 13}, {LTTY_VLNEXT, 14}, {LTTY_VMIN, 16}, {LTTY_VTIME, 17},
};

static uint64_t darwin_map_bits_to_darwin(uint32_t src, const DarwinBitPair *map, size_t n) {
    uint64_t out = 0;
    for (size_t i = 0; i < n; ++i) if (src & map[i].linux_bit) out |= map[i].darwin_bit;
    return out;
}

static uint32_t darwin_map_bits_to_linux(uint64_t src, const DarwinBitPair *map, size_t n) {
    uint32_t out = 0;
    for (size_t i = 0; i < n; ++i) if (src & map[i].darwin_bit) out |= map[i].linux_bit;
    return out;
}

static void darwin_termios_from_kernel(DarwinTermios *dst, const LinuxTermiosAbi *src) {
    memset(dst, 0, sizeof(*dst));
    dst->c_iflag = darwin_map_bits_to_darwin(src->input, darwin_termios_iflags,
                                             sizeof(darwin_termios_iflags) / sizeof(darwin_termios_iflags[0]));
    dst->c_oflag = darwin_map_bits_to_darwin(src->output, darwin_termios_oflags,
                                             sizeof(darwin_termios_oflags) / sizeof(darwin_termios_oflags[0]));
    if ((src->output & LTTY_TABDLY) == LTTY_XTABS) dst->c_oflag |= 0x4u;
    dst->c_cflag = (0x300u | 0x800u) | ((src->control & LTTY_HUPCL) ? 0x4000u : 0u); // CS8 | CREAD
    dst->c_lflag = darwin_map_bits_to_darwin(src->local, darwin_termios_lflags,
                                             sizeof(darwin_termios_lflags) / sizeof(darwin_termios_lflags[0]));
    for (size_t i = 0; i < sizeof(darwin_termios_cc) / sizeof(darwin_termios_cc[0]); ++i)
        dst->c_cc[darwin_termios_cc[i].darwin_idx] = src->cc[darwin_termios_cc[i].linux_idx];
    dst->c_ispeed = dst->c_ospeed = 38400;
}

static void darwin_termios_to_kernel(LinuxTermiosAbi *dst, const DarwinTermios *src) {
    memset(dst, 0, sizeof(*dst));
    dst->input = darwin_map_bits_to_linux(src->c_iflag, darwin_termios_iflags,
                                          sizeof(darwin_termios_iflags) / sizeof(darwin_termios_iflags[0]));
    dst->output = darwin_map_bits_to_linux(src->c_oflag, darwin_termios_oflags,
                                           sizeof(darwin_termios_oflags) / sizeof(darwin_termios_oflags[0]));
    if (src->c_oflag & 0x4u) dst->output |= LTTY_XTABS;
    dst->control = LTTY_B38400 | LTTY_CS8 | LTTY_CREAD | ((src->c_cflag & 0x4000u) ? LTTY_HUPCL : 0u);
    dst->local = darwin_map_bits_to_linux(src->c_lflag, darwin_termios_lflags,
                                          sizeof(darwin_termios_lflags) / sizeof(darwin_termios_lflags[0]));
    for (size_t i = 0; i < sizeof(darwin_termios_cc) / sizeof(darwin_termios_cc[0]); ++i)
        dst->cc[darwin_termios_cc[i].linux_idx] = src->c_cc[darwin_termios_cc[i].darwin_idx];
}

static int64_t darwin_fd_ioctl(KernelTask *task, int fd, uint32_t req, void *arg) {
    GuestFileDescription *file = guest_fd_acquire(task->process->files->table, fd);
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *res = guest_file_resource(file);
    int64_t r = (res && res->ops && res->ops->ioctl) ? res->ops->ioctl(res->metadata, req, arg) : -LINUX_ENOTTY;
    guest_file_release(file);
    return r;
}

int64_t darwin_ioctl(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    // Only requests with matching argument layouts cross into the shared FD implementation.
    static const struct { uint32_t darwin, common; } commands[] = {
        {0x20006601, KERNEL_FIOCLEX}, {0x20006602, KERNEL_FIONCLEX},
        {0x4004667f, KERNEL_FIONREAD}, {0x8004667e, KERNEL_FIONBIO}, {0x8004667d, KERNEL_FIOASYNC},
        {0x40087468, KERNEL_TIOCGWINSZ}, {0x80087467, KERNEL_TIOCSWINSZ},
        {0x2000740d, KERNEL_TIOCEXCL}, {0x2000740e, KERNEL_TIOCNXCL},
        {0x40047477, KERNEL_TIOCGPGRP}, {0x80047476, KERNEL_TIOCSPGRP},
        {0x20007461, KERNEL_TIOCSCTTY}, {0x20007471, KERNEL_TIOCNOTTY},
        {0x40047473, KERNEL_TIOCOUTQ}, {0x80047470, KERNEL_TIOCPKT},
    };
    if (!task->process->files) return -LINUX_ENOSYS;
    if (!guest_fd_get(task->process->files->table, (int)args[0])) return -LINUX_EBADF;
    switch ((uint32_t)args[1]) {
    case 0x20007454u: { // TIOCPTYGRANT
        uint32_t ptn = 0;
        int64_t r = darwin_fd_ioctl(task, (int)args[0], KERNEL_TIOCGPTN, &ptn);
        return r < 0 ? r : 0;
    }
    case 0x20007452u: { // TIOCPTYUNLK
        int32_t lock = 0;
        return darwin_fd_ioctl(task, (int)args[0], KERNEL_TIOCSPTLCK, &lock);
    }
    case 0x40807453u: { // TIOCPTYGNAME
        uint32_t ptn = 0;
        int64_t r = darwin_fd_ioctl(task, (int)args[0], KERNEL_TIOCGPTN, &ptn);
        if (r < 0) return r;
        char name[128] = {0};
        snprintf(name, sizeof(name), "/dev/pts/%u", (unsigned)ptn);
        return guest_copy_out(memory, args[2], name, sizeof(name)) ? -LINUX_EFAULT : 0;
    }
    case 0x40487413u: { // TIOCGETA
        LinuxTermiosAbi kt = {0};
        int64_t r = darwin_fd_ioctl(task, (int)args[0], KERNEL_TCGETS, &kt);
        if (r < 0) return r;
        DarwinTermios dt;
        darwin_termios_from_kernel(&dt, &kt);
        return guest_copy_out(memory, args[2], &dt, sizeof(dt)) ? -LINUX_EFAULT : 0;
    }
    case 0x80487414u: // TIOCSETA
    case 0x80487415u: // TIOCSETAW
    case 0x80487416u: { // TIOCSETAF
        DarwinTermios dt;
        if (guest_copy_in(memory, args[2], &dt, sizeof(dt))) return -LINUX_EFAULT;
        LinuxTermiosAbi kt;
        darwin_termios_to_kernel(&kt, &dt);
        uint32_t kreq = (uint32_t)args[1] == 0x80487414u ? KERNEL_TCSETS :
                        (uint32_t)args[1] == 0x80487415u ? KERNEL_TCSETSW : KERNEL_TCSETSF;
        return darwin_fd_ioctl(task, (int)args[0], kreq, &kt);
    }
    case 0x80047410u: { // TIOCFLUSH
        int32_t which = 0;
        if (guest_copy_in(memory, args[2], &which, sizeof(which))) return -LINUX_EFAULT;
        uint64_t kwhich = (which == 1) ? 0 : (which == 2) ? 1 : 2; // FREAD->TCIFLUSH, FWRITE->TCOFLUSH, else TCIOFLUSH
        return kernel_files_operation(task->process->files, memory, KFILE_IOCTL,
                                      (const uint64_t[6]){args[0], KERNEL_TCFLSH, kwhich});
    }
    case 0x2000745eu: // TIOCDRAIN
        return 0;
    case 0x80187301u: { // FSEVENTS_CLONE
        struct { uint64_t event_list; int32_t num_events; int32_t queue_depth; uint64_t fd_ptr; } req;
        if (guest_copy_in(memory, args[2], &req, sizeof(req))) return -LINUX_EFAULT;
        int64_t cfd = darwin_open_fsevents(task, DARWIN_O_CLOEXEC);
        if (cfd < 0) return cfd;
        int32_t out_fd = (int32_t)cfd;
        if (guest_copy_out(memory, req.fd_ptr, &out_fd, sizeof(out_fd))) {
            guest_fd_close((task->process->files ? task->process->files->table : NULL), out_fd);
            return -LINUX_EFAULT;
        }
        return 0;
    }
    case 0x80107364u: // FSEVENTS_DEVICE_FILTER
    case 0x20007365u: // FSEVENTS_WANT_COMPACT_EVENTS
    case 0x20007366u: // FSEVENTS_WANT_EXTENDED_INFO
    case 0x80047368u: // FSEVENTS_UNMOUNT_PENDING_ACK
        return 0;
    case 0x40087367u: { // FSEVENTS_GET_CURRENT_ID
        uint64_t id = 1;
        return guest_copy_out(memory, args[2], &id, sizeof(id)) ? -LINUX_EFAULT : 0;
    }
    case 0x40046501u: { // SIOCGKEVID (_IOR('e', 1, uint32_t))
        uint32_t id = 1;
        return guest_copy_out(memory, args[2], &id, sizeof(id)) ? -LINUX_EFAULT : 0;
    }
    case 0x800c6502u: { // SIOCSKEVFILT (_IOW('e', 2, struct kev_request))
        uint32_t req[3];
        return guest_copy_in(memory, args[2], req, sizeof(req)) ? -LINUX_EFAULT : 0;
    }
    case 0x400c6503u: { // SIOCGKEVFILT (_IOR('e', 3, struct kev_request))
        uint32_t req[3] = {0, 0, 0};
        return guest_copy_out(memory, args[2], req, sizeof(req)) ? -LINUX_EFAULT : 0;
    }
    case 0xc0206911u:   // SIOCGIFFLAGS (_IOWR('i', 17, struct ifreq))
    case 0xc0206933u:   // SIOCGIFMTU (_IOWR('i', 51, struct ifreq))
    case 0xc02069adu:   // SIOCGIFFUNCTIONALTYPE (_IOWR('i', 173, struct ifreq))
    case 0xc02c6938u: { // SIOCGIFMEDIA (_IOWR('i', 56, struct ifmediareq))
        char name[17] = {0};
        if (guest_copy_in(memory, args[2], name, 16)) return -LINUX_EFAULT;
        int is_lo = !strcmp(name, "lo0");
        int is_en = !strcmp(name, "en0");
        if (!is_lo && !is_en) return -LINUX_ENXIO;
        if (args[1] == 0xc0206911u) { // SIOCGIFFLAGS
            int16_t flags = is_lo ? (int16_t)0x8049 : (int16_t)0x8843;
            return guest_copy_out(memory, args[2] + 16, &flags, sizeof(flags)) ? -LINUX_EFAULT : 0;
        }
        if (args[1] == 0xc0206933u) { // SIOCGIFMTU
            int32_t mtu = is_lo ? 16384 : 1500;
            return guest_copy_out(memory, args[2] + 16, &mtu, sizeof(mtu)) ? -LINUX_EFAULT : 0;
        }
        if (args[1] == 0xc02069adu) { // SIOCGIFFUNCTIONALTYPE
            uint32_t ftype = is_lo ? 1u /* LOOPBACK */ : 3u /* IFRTYPE_FUNCTIONAL_WIFI_INFRA */;
            return guest_copy_out(memory, args[2] + 16, &ftype, sizeof(ftype)) ? -LINUX_EFAULT : 0;
        }
        // SIOCGIFMEDIA: ifm_current(16)=IFM_ETHER, ifm_status(24)=IFM_AVALID|IFM_ACTIVE, ifm_active(28)=IFM_ETHER
        uint32_t media = 0x20u;
        uint32_t status = 0x3u;
        if (guest_copy_out(memory, args[2] + 16, &media, sizeof(media)) ||
            guest_copy_out(memory, args[2] + 24, &status, sizeof(status)) ||
            guest_copy_out(memory, args[2] + 28, &media, sizeof(media)))
            return -LINUX_EFAULT;
        return 0;
    }
    case 0xc1206949u: { // SIOCGIFAFLAG_IN6 (_IOWR('i', 73, struct in6_ifreq))
        GuestFileDescription *file = guest_fd_acquire(task->process->files->table, (int)args[0]);
        if (!file) return -LINUX_EBADF;
        KernelStat st = {0};
        int st_err = kernel_file_stat(file, &st);
        guest_file_release(file);
        if (st_err || (st.mode & KERNEL_S_IFMT) != KERNEL_S_IFSOCK) return -LINUX_ENOTTY;
        uint8_t ifr[288];
        if (guest_copy_in(memory, args[2], ifr, sizeof(ifr))) return -LINUX_EFAULT;
        char name[17] = {0};
        memcpy(name, ifr, 16);
        const char *kname = !strcmp(name, "lo0") ? "lo" : (!strcmp(name, "en0") ? "eth0" : name);
        const KernelNetInterface *device = kernel_net_interface(kname, 0);
        if (!device) return -LINUX_ENXIO;
        if (!device->ipv6_prefix || memcmp(ifr + 24, device->ipv6, sizeof(device->ipv6)))
            return -LINUX_EADDRNOTAVAIL;
        int32_t flags6 = 0;
        return guest_copy_out(memory, args[2] + 16, &flags6, sizeof(flags6)) ? -LINUX_EFAULT : 0;
    }
    default: break;
    }
    for (size_t i = 0; i < sizeof(commands) / sizeof(commands[0]); ++i) {
        if (args[1] == commands[i].darwin)
            return kernel_files_operation(task->process->files, memory, KFILE_IOCTL,
                                           (const uint64_t[6]){args[0], commands[i].common, args[2]});
    }
    return -LINUX_ENOTTY;
}

int64_t darwin_fsctl(KernelTask *task, const DarwinHost *darwin,
                            const uint64_t args[8], int by_fd) {
    KernelFiles *files = task->process->files;
    if (!files || args[3]) return -LINUX_ENOSYS;
    KernelProcess *process = task->process;
    const GuestMemory *memory = process->memory;
    char path[DARWIN_PATH_MAX];
    if (by_fd) {
        const GuestFdResource *file = guest_fd_get(files->table, (int)args[0]);
        if (!file) return -LINUX_EBADF;
        int error = kernel_files_describe_file(files, file, path, sizeof(path));
        if (error) return -LINUX_EOPNOTSUPP;
    } else {
        int error = guest_copy_string(memory, args[0], path, sizeof(path));
        if (error) return error;
        KernelPath resolved;
        error = kernel_path_resolve(files, KERNEL_AT_FDCWD, path, KERNEL_PATH_FOLLOW, &resolved);
        if (error) return error;
        error = kernel_path_guest_name(&resolved, path, sizeof(path));
        kernel_path_release(&resolved);
        if (error) return error;
    }
    int access = kernel_ptable_darwin_sandbox_fsctl(kernel_cred_table(process), process->pid, (uint32_t)args[1]);
    if (access) return access > 0 ? -LINUX_EPERM : access;
    if (args[1] == DARWIN_FSCTL_APFS_GET_GRAFT_INFO) {
        struct { uint16_t count, flags; uint32_t reserved; uint64_t records; } info;
        if (guest_copy_in(memory, args[2], &info, sizeof(info))) return -LINUX_EFAULT;
        memset(&info, 0, sizeof(info));
        return guest_copy_out(memory, args[2], &info, sizeof(info));
    }
    if (args[1] != DARWIN_FSCTL_ROOT_DEVICE_STATUS || !darwin->root_device_status) return -LINUX_ENOSYS;
    if (strcmp(path, "/")) return -LINUX_EOPNOTSUPP;
    uint64_t status;
    int error = darwin->root_device_status(&status);
    return error ? error : guest_copy_out(memory, args[2], &status, sizeof(status));
}

int64_t darwin_resource_limit(KernelTask *task, GuestSyscall *call, int set) {
    // Darwin accepts the POSIX variant in the resource number and orders the final limits differently.
    static const unsigned linux_resource[] = {0, 1, 2, 3, 4, 9, 8, 6, 7};
    unsigned resource = (uint32_t)call->args[0] & ~0x1000u;
    if (resource >= sizeof(linux_resource) / sizeof(linux_resource[0])) return -LINUX_EINVAL;
    call->args[0] = linux_resource[resource];
    call->number = set ? 164 : 163;
    int64_t result = kernel_darwin_linux_syscall(task, call).value;
    if (result || set) return result;
    const GuestMemory *memory = task->process->memory;
    uint64_t limits[2];
    int error = guest_copy_in(memory, call->args[1], limits, sizeof(limits));
    if (error) return error;
    for (size_t i = 0; i < 2; ++i)
        if (limits[i] > INT64_MAX) limits[i] = INT64_MAX; // Darwin RLIM_INFINITY
    return guest_copy_out(memory, call->args[1], limits, sizeof(limits));
}

int64_t darwin_priority(KernelTask *task, const uint64_t args[6], int set) {
    unsigned scope = (uint32_t)args[0];
    uint32_t who = (uint32_t)args[1];
    if (scope > DARWIN_PRIORITY_USER || who > INT32_MAX) return -LINUX_EINVAL;
    const KernelCredentials *caller = kernel_task_cred(task);
    if (scope == DARWIN_PRIORITY_USER) {
        who = who ? kernel_cred_canonical_id(task, KERNEL_UID_MAP, who) : caller->euid;
        if (who == UINT32_MAX) return -LINUX_ESRCH;
    }
    int nice = (int32_t)args[2];
    int error = kernel_ptable_darwin_priority(kernel_cred_table(task->process), task->process->pid, caller,
                                            scope, who, set, &nice);
    if (error) return error;
    // A negative nice value is still a successful signed 32-bit result.
    return set ? 0 : (uint32_t)nice;
}

int darwin_iopolicy(KernelTask *task, const uint64_t args[6]) {
    enum { IO_POLICY_GET = 1, IO_POLICY_SET, IO_POLICY_DISK = 0 };
    unsigned command = (uint32_t)args[0];
    if (command != IO_POLICY_GET && command != IO_POLICY_SET) return -LINUX_EINVAL;
    struct { int32_t scope, type, policy; } request;
    KernelProcess *process = task->process;
    if (guest_copy_in(process->memory, args[1], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.type != IO_POLICY_DISK) {
        if (request.type > 0 && request.type < 16 &&
            (request.scope == DARWIN_DISK_PROCESS || request.scope == DARWIN_DISK_THREAD)) {
            int error = kernel_ptable_darwin_vfs_policy(kernel_cred_table(process), process->pid, task->tid,
                                                        request.scope, request.type, command == IO_POLICY_SET,
                                                        &request.policy);
            if (error || command == IO_POLICY_SET) return error;
            return guest_copy_out(process->memory, args[1], &request, sizeof(request));
        }
        if (command == IO_POLICY_SET) return 0;
        request.policy = 0;
        return guest_copy_out(process->memory, args[1], &request, sizeof(request));
    }
    if (request.scope < DARWIN_DISK_PROCESS || request.scope > DARWIN_DISK_BACKGROUND) return -LINUX_EINVAL;
    int error = kernel_ptable_darwin_disk_policy(kernel_cred_table(process), process->pid, task->tid,
                                               request.scope, command == IO_POLICY_SET, &request.policy);
    if (error || command == IO_POLICY_SET) return error;
    return guest_copy_out(process->memory, args[1], &request, sizeof(request));
}

int darwin_fd_guest_path(KernelTask *task, int fd, char *path, size_t cap) {
    if (!task || !task->process || !task->process->files || !path || !cap) return -LINUX_EINVAL;
    KernelFiles *files = task->process->files;
    GuestFileDescription *desc = guest_fd_acquire(files->table, fd);
    if (!desc) return -LINUX_EBADF;
    const GuestFdResource *file = guest_file_resource(desc);
    int error = kernel_files_describe_file(files, file, path, cap);
    if (error) {
        uint64_t number = 0;
        struct DarwinOpenedPaths *paths = __atomic_load_n(&kernel_darwin_state(task->process)->opened_paths, __ATOMIC_ACQUIRE);
        if (paths && !file_number(desc, &number) && number) {
            int64_t got = kernel_ino_path_table_get(&paths->table, number, path, cap);
            if (got > 0) error = 0;
        }
    }
    guest_file_release(desc);
    return error;
}

int darwin_getpath(KernelTask *task, const GuestMemory *memory, const uint64_t args[6]) {
    char path[DARWIN_PATH_MAX];
    int error = darwin_fd_guest_path(task, (int)args[0], path, sizeof(path));
    return error ? error : guest_copy_out(memory, args[2], path, strlen(path) + 1);
}

static uint32_t darwin_directory_flags(uint32_t flags) {
    return (flags & KERNEL_FILE_NOUNLINK ? DARWIN_SF_NOUNLINK : 0) |
           (flags & KERNEL_FILE_DATAVAULT ? DARWIN_UF_DATAVAULT : 0);
}

static int darwin_is_system_volume_path(const char *path) {
    return path && !strncmp(path, "/System/Volumes/", 16) && path[16] != '\0';
}

static int darwin_is_data_volume_path(const char *path) {
    return path && (!strcmp(path, "/System/Volumes/Data") || !strncmp(path, "/System/Volumes/Data/", 21));
}

static const char *darwin_apfs_device_name(const char *mounted_on, char out[32]) {
    if (!mounted_on || !strcmp(mounted_on, "/")) return "/dev/disk1s1";
    if (!strcmp(mounted_on, "/System/Volumes/Data")) return "/dev/disk1s2";
    uint32_t h = 2166136261u;
    for (const char *s = mounted_on; *s; ++s) h = (h ^ (uint8_t)*s) * 16777619u;
    uint32_t slice = 3u + (h % 240u);
    static const char prefix[] = "/dev/disk1s";
    memcpy(out, prefix, sizeof(prefix) - 1);
    char *p = out + sizeof(prefix) - 1;
    if (slice >= 100u) *p++ = (char)('0' + slice / 100u);
    if (slice >= 10u) *p++ = (char)('0' + (slice / 10u) % 10u);
    *p++ = (char)('0' + slice % 10u);
    *p = '\0';
    return out;
}

int32_t darwin_mount_fsid0(const KernelMount *mount, const char *mounted_on, const KernelStatfs *status,
                                  uint64_t dev) {
    // The data volume shares its host device with the root, and must not share its volume id.
    if (mounted_on && !strcmp(mounted_on, "/System/Volumes/Data") && dev) return (int32_t)(dev ^ 1u);
    // On Darwin, CarbonCore/FSNode_VolumeMounted matches stat/getattrlist st_dev
    // against statfs/getfsstat f_fsid.val[0]. Always prefer dev when available
    // (on Linux/Windows hosts statfs.f_fsid[0] is unrelated to st_dev).
    (void)mount;
    if (dev) return (int32_t)dev;
    if (status && status->f_fsid[0]) return status->f_fsid[0];
    uint32_t h = 2166136261u;
    const char *s = mounted_on ? mounted_on : "";
    for (; *s; ++s) h = (h ^ (uint8_t)*s) * 16777619u;
    return (int32_t)(256u + (h & 0x00ffffffu));
}

// Some generated resources have an owning filesystem but no printable path.
static const KernelMount *darwin_file_mount(const KernelFiles *files, const GuestFdResource *file) {
    const KernelMount *mount = kernel_files_file_mount(files, file); // a process without descriptors has no mounts
    return mount && !mount->detached ? mount : NULL;
}

// Volume clients key both directories and files by their backing device.
void darwin_volume_identity(KernelStat *st, const KernelMount *mount) {
    if (st->file_flags & KERNEL_FILE_BACKING_ID) {
        st->dev = st->backing_dev;
        st->ino = st->backing_ino;
    }
    // Generated filesystems can report dev=0. CarbonCore needs a distinct
    // device on every mount, identical to the first word of its fsid,
    // with a non-zero Darwin major number (bits 24..31).
    if (!st->dev && mount) st->dev = (uint32_t)darwin_mount_fsid0(mount, mount->prefix, NULL, 0);
    if (st->dev && !(st->dev & 0xff000000u)) st->dev |= 0x01000000u;
}

static void darwin_aux_volume_override(const char *pathname, const char **on, uint64_t *dev) {
    if (!pathname || !on || !*on || strcmp(*on, "/") != 0) return;
    static const struct { const char *prefix; size_t len; uint32_t tag; } aux_vols[] = {
        {"/System/Volumes/Preboot", 23, 0x00100000u},
        {"/System/Volumes/VM", 18, 0x00200000u},
        {"/System/Volumes/Update", 22, 0x00300000u},
        {"/System/Volumes/Hardware", 24, 0x00400000u},
        {"/System/Volumes/xarts", 21, 0x00500000u},
        {"/System/Volumes/iSCPreboot", 26, 0x00600000u},
        {"/System/Volumes/Recovery", 24, 0x00700000u},
        {"/System/Volumes/BaseSystem", 26, 0x00800000u},
    };
    for (size_t i = 0; i < sizeof(aux_vols) / sizeof(aux_vols[0]); ++i) {
        if (!strncmp(pathname, aux_vols[i].prefix, aux_vols[i].len) &&
            (pathname[aux_vols[i].len] == '\0' || pathname[aux_vols[i].len] == '/')) {
            *on = aux_vols[i].prefix;
            if (dev) *dev = (*dev ^ aux_vols[i].tag) | 0x01000000u;
            return;
        }
    }
}

static int darwin_stat_fill(KernelTask *task, const GuestMemory *memory, const uint64_t args[6],
                            int64_t syscall, int allow_null_output) {
    KernelFiles *files = task->process->files;
    KernelStat st;
    const KernelMount *mount = NULL;
    int error;
    uint64_t output = args[1];
    char stat_path[DARWIN_PATH_MAX];
    stat_path[0] = '\0';
    if (syscall == 339) { // fstat64
        GuestFileDescription *file = guest_fd_acquire(files->table, (int)args[0]);
        if (!file) return -LINUX_EBADF;
        error = kernel_file_stat(file, &st);
        if (!error && kernel_tmpfs_is_shm_object(guest_file_resource(file))) {
            st = (KernelStat){.mode = st.mode & 07777, .uid = st.uid, .gid = st.gid, .size = st.size};
        }
        if (!error && !st.dev) mount = darwin_file_mount(files, guest_file_resource(file));
        if (!error && ((st.mode & 0170000u) == 0100000u || (st.mode & 0170000u) == 0040000u))
            (void)kernel_files_describe_file(files, guest_file_resource(file), stat_path, sizeof(stat_path));
        guest_file_release(file);
    } else if (syscall == 469 || syscall == 470) { // fstatat, fstatat64
        enum {
            DARWIN_AT_REALDEV = 0x0200,
            DARWIN_AT_FDONLY = 0x0400,
            DARWIN_AT_RESOLVE_BENEATH = 0x2000,
            DARWIN_AT_UNIQUE = 0x8000,
        };
        uint64_t allowed = DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY |
                           DARWIN_AT_REALDEV | DARWIN_AT_FDONLY |
                           DARWIN_AT_RESOLVE_BENEATH | DARWIN_AT_UNIQUE;
        if (args[3] & ~allowed) return -LINUX_EINVAL;
        int dirfd = (int)args[0] == DARWIN_AT_FDCWD ? KERNEL_AT_FDCWD : (int)args[0];
        if (args[3] & DARWIN_AT_FDONLY) {
            GuestFileDescription *file = guest_fd_acquire(files->table, dirfd);
            if (!file) return -LINUX_EBADF;
            error = kernel_file_stat(file, &st);
            if (!error && !st.dev) mount = darwin_file_mount(files, guest_file_resource(file));
            if (!error && ((st.mode & 0170000u) == 0100000u || (st.mode & 0170000u) == 0040000u))
                (void)kernel_files_describe_file(files, guest_file_resource(file), stat_path, sizeof(stat_path));
            guest_file_release(file);
        } else {
            unsigned flags = (args[3] & (DARWIN_AT_SYMLINK_NOFOLLOW | DARWIN_AT_SYMLINK_NOFOLLOW_ANY))
                             ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
            error = guest_copy_string(memory, args[1], stat_path, sizeof(stat_path));
            if (!error) {
                char walk_path[KERNEL_PATH_MAX];
                memcpy(walk_path, stat_path, strlen(stat_path) + 1);
                error = kernel_files_stat_named(files, dirfd, walk_path, flags, &st, &mount, NULL, 0);
            }
            if (dirfd != KERNEL_AT_FDCWD) stat_path[0] = '\0';
        }
        output = args[2];
    } else {
        unsigned flags = syscall == 340 ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        error = guest_copy_string(memory, args[0], stat_path, sizeof(stat_path));
        if (!error) {
            char walk_path[KERNEL_PATH_MAX];
            memcpy(walk_path, stat_path, strlen(stat_path) + 1);
            error = kernel_files_stat_named(files, KERNEL_AT_FDCWD, walk_path, flags, &st, &mount, NULL, 0);
        }
    }
    if (error) return error;
    darwin_volume_identity(&st, mount);
    if (stat_path[0] == '/' && !strncmp(stat_path, "/System/Volumes/", 16)) {
        const char *synthetic_on = "/";
        darwin_aux_volume_override(stat_path, &synthetic_on, &st.dev);
    }
    darwin_sim_cache_harmonize_ino(stat_path, &st);
    DarwinStat64 result = {
        .dev = (int32_t)st.dev, .ino = st.ino, .mode = (uint16_t)st.mode,
        .nlink = (uint16_t)st.nlink, .uid = st.uid, .gid = st.gid, .rdev = (int32_t)st.rdev,
        .size = st.size, .blksize = (int32_t)st.blksize, .blocks = st.blocks,
        .flags = darwin_directory_flags(st.file_flags),
        .atime = {st.atime.sec, st.atime.nsec}, .mtime = {st.mtime.sec, st.mtime.nsec},
        .ctime = {st.ctime.sec, st.ctime.nsec}, .birthtime = {st.btime.sec, st.btime.nsec},
    };
    if (!output) return allow_null_output ? 0 : -LINUX_EFAULT;
    return guest_copy_out(memory, output, &result, sizeof(result));
}

int darwin_stat(KernelTask *task, const GuestMemory *memory, const uint64_t args[6], int64_t syscall) {
    return darwin_stat_fill(task, memory, args, syscall, 0);
}

int darwin_validate_xsecurity(const GuestMemory *memory, uint64_t xsec_addr) {
    if (xsec_addr <= 1) return 0; // NULL or _FILESEC_REMOVE_ACL ((void *)1)
    uint32_t magic = 0;
    if (guest_copy_in(memory, xsec_addr, &magic, sizeof(magic))) return -LINUX_EFAULT;
    return magic == 0x012cc16du ? 0 : -LINUX_EINVAL;
}

int64_t darwin_stat_extended(KernelTask *task, const GuestMemory *memory,
                                    const uint64_t args[6], int64_t syscall) {
    typedef struct {
        uint32_t magic;
        uint8_t owner[16];
        uint8_t group[16];
        uint32_t entrycount;
        uint32_t acl_flags;
    } DarwinKauthFilesecEmpty;
    _Static_assert(sizeof(DarwinKauthFilesecEmpty) == 44, "Darwin empty kauth_filesec size");
    if (args[2] && !args[3]) return -LINUX_EINVAL;
    int64_t base = syscall == 343 ? 339 : (syscall == 342 ? 340 : 338);
    int error = darwin_stat_fill(task, memory, args, base, 1);
    if (error) return error;
    if (!args[3]) return 0;
    uint64_t cap = 0;
    if (guest_copy_in(memory, args[3], &cap, sizeof(cap))) return -LINUX_EFAULT;
    static const DarwinKauthFilesecEmpty empty_sec = {
        .magic = 0x012cc16du,
        .entrycount = 0xffffffffu,
    };
    if (args[2] && cap >= sizeof(empty_sec) &&
        guest_copy_out(memory, args[2], &empty_sec, sizeof(empty_sec)))
        return -LINUX_EFAULT;
    uint64_t out_size = sizeof(empty_sec);
    return guest_copy_out(memory, args[3], &out_size, sizeof(out_size)) ? -LINUX_EFAULT : 0;
}

int64_t darwin_chmod_extended(KernelTask *task, const GuestMemory *memory,
                                     const uint64_t args[6], int by_fd) {
    int err = darwin_validate_xsecurity(memory, args[4]);
    if (err) return err;
    uint32_t uid = (uint32_t)args[1], gid = (uint32_t)args[2], mode = (uint32_t)args[3];
    int has_uid = uid != UINT32_MAX || gid != UINT32_MAX;
    int has_mode = mode != UINT32_MAX && mode != 0xffffu;
    if (!args[4] && !has_uid && !has_mode) return -LINUX_EINVAL;
    if (!has_mode && !has_uid) {
        if (by_fd) {
            GuestFileDescription *file = guest_fd_acquire(task->process->files->table, (int)args[0]);
            if (!file) return -LINUX_EBADF;
            guest_file_release(file);
            return 0;
        }
        KernelStat st;
        const KernelMount *mount = NULL;
        return kernel_files_stat_at(task->process->files, memory, KERNEL_AT_FDCWD, args[0], 0, &st, &mount);
    }
    if (has_mode) {
        GuestSyscall c = by_fd
            ? (GuestSyscall){.number = 52, .args = {args[0], mode & 07777u}}
            : (GuestSyscall){.number = 53, .args = {(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], mode & 07777u}};
        int64_t r = kernel_darwin_linux_syscall(task, &c).value;
        if (r < 0) return r;
    }
    if (has_uid) {
        GuestSyscall c = by_fd
            ? (GuestSyscall){.number = 55, .args = {args[0], uid, gid}}
            : (GuestSyscall){.number = 54, .args = {(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], uid, gid, 0}};
        int64_t r = kernel_darwin_linux_syscall(task, &c).value;
        if (r < 0) return r;
    }
    return 0;
}

int64_t darwin_open_extended(KernelTask *task, const DarwinHost *darwin, const GuestMemory *memory, const uint64_t args[6]) {
    int err = darwin_validate_xsecurity(memory, args[5]);
    if (err) return err;
    GuestSyscall call = {.args = {(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[1], args[4]}};
    int64_t fd = darwin_open(task, darwin, &call, 0, 0);
    if (fd >= 0 && ((uint32_t)args[2] != UINT32_MAX || (uint32_t)args[3] != UINT32_MAX)) {
        GuestSyscall ch = {.number = 55, .args = {(uint64_t)fd, (uint32_t)args[2], (uint32_t)args[3]}};
        int64_t r = kernel_darwin_linux_syscall(task, &ch).value;
        if (r < 0) {
            GuestSyscall cl = {.number = 57, .args = {(uint64_t)fd}};
            (void)kernel_darwin_linux_syscall(task, &cl);
            return r;
        }
    }
    return fd;
}

int64_t darwin_mk_extended(KernelTask *task, const GuestMemory *memory,
                                  const uint64_t args[6], int is_mkdir) {
    int err = darwin_validate_xsecurity(memory, args[4]);
    if (err) return err;
    GuestSyscall call = is_mkdir
        ? (GuestSyscall){.number = 34, .args = {(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0], args[3]}}
        : (GuestSyscall){.number = 33, .args = {(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                                                UINT32_C(0010000) | ((uint32_t)args[3] & 07777u), 0}};
    int64_t r = kernel_darwin_linux_syscall(task, &call).value;
    if (r >= 0 && ((uint32_t)args[1] != UINT32_MAX || (uint32_t)args[2] != UINT32_MAX)) {
        GuestSyscall ch = {.number = 54, .args = {(uint64_t)(int64_t)KERNEL_AT_FDCWD, args[0],
                                                (uint32_t)args[1], (uint32_t)args[2], 0}};
        int64_t cr = kernel_darwin_linux_syscall(task, &ch).value;
        if (cr < 0) return cr;
    }
    return r;
}

// The process table exposes DER entitlements only for verified platform code.
int darwin_has_entitlement(KernelTask *task, const char *name) {
    KernelDarwinEntitlements *entitlements = malloc(sizeof(*entitlements));
    if (!entitlements) return 0;
    int result = kernel_ptable_darwin_signature(kernel_cred_table(task->process), task->process->pid,
                                                kernel_getpid(task), 0, NULL, entitlements, KERNEL_DARWIN_SIGNING_BLOBS);
    int enabled = !result && darwin_der_entitlement_enabled(entitlements->bytes, entitlements->size, name);
    free(entitlements);
    return enabled;
}

// A per-user data vault is a direct child of the user's Darwin data directory.
// Match the actual open directory, not the path the caller originally used.
int darwin_user_vault(KernelTask *task, const char *path, const KernelStat *status, const char *label) {
    if (status->uid != kernel_task_cred(task)->euid || (status->file_flags & KERNEL_FILE_NOUNLINK))
        return 0;
    const DarwinVaultLabel *pending = &kernel_darwin_state(task->process)->pending_vault;
    if (!label && pending->name[0] && pending->owner == status->uid) {
        if (pending->dev == status->dev && pending->ino == status->ino) {
            label = pending->name;
        } else if (pending->root_path[0] && darwin_sandbox_path_contains(pending->root_path, path)) {
            static const char prefix[] = "com.apple.rootless.storage.";
            char key[DARWIN_SANDBOX_STORAGE_KEY_SIZE];
            size_t len = strlen(pending->name);
            if (sizeof(prefix) - 1 + len >= sizeof(key)) return 0;
            memcpy(key, prefix, sizeof(prefix) - 1);
            memcpy(key + sizeof(prefix) - 1, pending->name, len + 1);
            return darwin_has_entitlement(task, key);
        }
    }
    char key[DARWIN_SANDBOX_STORAGE_KEY_SIZE];
    return darwin_sandbox_vault_key(path, label, key) && darwin_has_entitlement(task, key);
}

static int darwin_check_file_flags(void *context, const char *path, const char *mount_path, const KernelStat *status) {
    KernelTask *task = context;
    if (kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0 &&
        !darwin_user_vault(task, path, status, NULL)) return -LINUX_EPERM;
    const DarwinSandboxFile file = {.path = path, .mount_path = mount_path,
                                    .mode = status->mode ? status->mode : 0040000};
    int access = kernel_ptable_darwin_sandbox_file(kernel_cred_table(task->process), task->process->pid,
                                                  KERNEL_POLICY_WRITE_FLAGS, &file);
    return access > 0 ? -LINUX_EPERM : access;
}

static int darwin_apply_file_flags(KernelTask *task, int dirfd, const char *path, uint32_t flags, int nofollow) {
    if (flags & ~(DARWIN_SF_NOUNLINK | DARWIN_UF_DATAVAULT)) return -LINUX_EOPNOTSUPP;
    int user = kernel_cred_guest_id(task, KERNEL_UID_MAP, kernel_task_cred(task)->euid) != 0;
    if (user && flags != DARWIN_UF_DATAVAULT) return -LINUX_EPERM;
    int access = kernel_ptable_darwin_sandbox_file(kernel_cred_table(task->process), task->process->pid,
                                                  KERNEL_POLICY_WRITE_FLAGS, NULL);
    if (access < 0) return access;
    uint32_t kflags = (flags & DARWIN_SF_NOUNLINK ? KERNEL_FILE_NOUNLINK : 0) |
                      (flags & DARWIN_UF_DATAVAULT ? KERNEL_FILE_DATAVAULT : 0);
    return kernel_files_set_file_flags(task->process->files, dirfd, path, kflags, nofollow,
                                       (user || access) ? darwin_check_file_flags : NULL, task);
}

int darwin_fchflags(KernelTask *task, int fd, uint32_t flags) {
    return darwin_apply_file_flags(task, fd, NULL, flags, 0);
}

// A host tree can contain more than one volume. Only walk parents for a
// device different from the mount root. Use guest paths, including whiteouts.
static int darwin_may_be_nested(const KernelMount *mount, uint64_t dev) {
    if (!mount || !dev || strcmp(mount->prefix, "/")) return 0;
    if (mount->ops == &kernel_overlayfs_ops) return kernel_overlayfs_root_device(mount->fs) != dev;
    return __atomic_load_n(&mount->has_root_id, __ATOMIC_ACQUIRE) != 1 || mount->root_id.dev != dev;
}

// Ask the overlay to identify a contiguous run of parents during one
// walk. Never reuse it for another statfs: either layer may have changed.
static int darwin_volume_parents(KernelFiles *files, const KernelMount *mount, char *path, size_t *length,
                                 uint64_t dev) {
    if (!files || !files->fs || !mount->volume_tree || files->fs->root.mount || files->fs->root_unavailable ||
        mount->detached || mount->bind_origin || kernel_files_may_use(mount->ops)) return 0;
    char *slash = strrchr(path, '/');
    if (!slash || slash == path) return 0;
    *slash = 0;
    size_t parent = (size_t)(slash - path);
    size_t prefix = 0;
    uint64_t device = 0;
    KernelTask *task = kernel_current;
    int eligible = strchr(path + 1, '/') && kernel_files_find_mount(files, path, NULL) == mount &&
                   (!mount->fallback || !kernel_path_below(path, mount->fallback->prefix));
    // A single broker walk must not skip a guest container boundary.
    for (size_t end = parent; eligible && task && task->process && end > 0;) {
        char saved = path[end];
        path[end] = 0;
        eligible = !kernel_ptable_darwin_container_access(kernel_cred_table(task->process), task->process->pid,
                                                          kernel_task_cred(task)->euid, path);
        path[end] = saved;
        do { --end; } while (path[end] != '/');
    }
    int ok = eligible && !mount->volume_tree(mount->fs, path + 1, &device, &prefix);
    *slash = '/';
    if (!ok || !prefix || prefix >= parent || path[1 + prefix] != '/') return 0;
    // The fd's own name need not still exist. Its parent on another
    // device means that the original name is already the volume root.
    if (device != dev) return 1;
    *length = 1 + prefix;
    path[*length] = 0;
    // A transition inside the probe is conclusive. Otherwise the
    // mount root itself must still be checked by the normal resolver.
    return strchr(path + 1, '/') != NULL;
}

static const char *darwin_volume_root(KernelFiles *files, const KernelMount *mount, const char *path,
                                      uint64_t dev, char storage[DARWIN_PATH_MAX]) {
    if (!mount) return "/";
    if (!strcmp(mount->prefix, "/") && darwin_is_data_volume_path(path)) return "/System/Volumes/Data";
    // Without the process's file table (a descriptor that names only its owner mount) there is no
    // tree to walk: the mount point is the answer.
    if (!files || !path || path[0] != '/' || !path[1] || !darwin_may_be_nested(mount, dev)) return mount->prefix;
    size_t length = strnlen(path, DARWIN_PATH_MAX);
    if (length == DARWIN_PATH_MAX) return mount->prefix;
    memcpy(storage, path, length + 1);
    while (length > 1 && storage[length - 1] == '/') storage[--length] = 0;
    if (kernel_current && kernel_current->process)
        kernel_files_sync(files, kernel_current->process->instance);
    if (darwin_volume_parents(files, mount, storage, &length, dev)) return storage;
    while (length > 1) {
        char *slash = strrchr(storage, '/');
        size_t parent_len = slash == storage ? 1 : (size_t)(slash - storage);
        char saved = storage[parent_len];
        storage[parent_len] = 0;
        // Resolve each parent as a metadata query. On an overlay the broker
        // can walk both layers in one request. Rewalking each component and
        // then asking for its stat separately was quadratic in path depth.
        KernelPath parent;
        KernelStat st = {0};
        if (kernel_path_resolve_stat(files, KERNEL_AT_FDCWD, storage, KERNEL_PATH_FOLLOW, &parent, &st)) break;
        int error = 0;
        if (!st.mode)
            error = parent.mount->ops->stat ?
                parent.mount->ops->stat(parent.mount->fs, parent.node, parent.rest, 0, &st) : -LINUX_EOPNOTSUPP;
        if (!error) darwin_volume_identity(&st, parent.mount);
        kernel_path_release(&parent);
        if (error) break;
        if (st.dev != dev) {
            storage[parent_len] = saved;
            return storage;
        }
        length = parent_len;
    }
    return mount->prefix;
}

static uint32_t darwin_mount_type(const KernelMount *mount, const char *mounted_on) {
    if ((mount && (mount->ops == &kernel_overlayfs_ops || !strcmp(mount->prefix, "/"))) ||
        (mounted_on && !strcmp(mounted_on, "/"))) return 22u;
    return mounted_on && !strcmp(mounted_on, "/dev") ? 19u : 20u;
}

// KernelStatfs follows statvfs. Darwin counts blocks in allocation units
// (f_frsize) and reports the preferred transfer size separately as f_iosize.
static uint32_t darwin_allocation_size(const KernelStatfs *fs) {
    if (fs->f_frsize > 0) return (uint32_t)fs->f_frsize;
    return fs->f_bsize > 0 ? (uint32_t)fs->f_bsize : 4096u;
}

static int darwin_put_statfs(const GuestMemory *memory, uint64_t output, const KernelMount *mount,
                             const char *mounted_on, const KernelStatfs *status, uint64_t dev) {
    enum { MNT_RDONLY = 1, MNT_LOCAL = 0x1000, MNT_ROOTFS = 0x4000, MNT_DOVOLFS = 0x8000, MNT_DONTBROWSE = 0x100000 };
    const int is_root = mounted_on && !strcmp(mounted_on, "/");
    const uint32_t ftype = darwin_mount_type(mount, mounted_on);
    const int is_apfs = ftype == 22u;
    const int is_devfs = ftype == 19u;
    const int32_t fsid0 = darwin_mount_fsid0(mount, mounted_on, status, dev);
    const int32_t fsid1 = status->f_fsid[1] ? status->f_fsid[1] : (int32_t)ftype;
    DarwinStatfs64 result = {
        .block_size = darwin_allocation_size(status),
        .io_size = status->f_bsize > 0 ? (int32_t)status->f_bsize : (int32_t)darwin_allocation_size(status),
        .blocks = status->f_blocks, .blocks_free = status->f_bfree, .blocks_available = status->f_bavail,
        .files = status->f_files, .files_free = status->f_ffree, .fsid = {fsid0, fsid1},
        .type = ftype,
        .flags = MNT_LOCAL | (is_apfs ? MNT_DOVOLFS : MNT_DONTBROWSE),
    };
    if (mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) result.flags |= MNT_RDONLY;
    if (is_root) result.flags |= MNT_ROOTFS;
    if (darwin_is_system_volume_path(mounted_on)) result.flags |= MNT_DONTBROWSE;
    const char *tname = is_apfs ? "apfs" : (is_devfs ? "devfs" : "vmia");
    strcpy(result.type_name, tname);
    if (mounted_on) strcpy(result.mounted_on, mounted_on);
    char dev_buf[32];
    if (mount) strcpy(result.mounted_from, is_apfs ? darwin_apfs_device_name(mounted_on, dev_buf) : tname);
    return guest_copy_out(memory, output, &result, sizeof(result));
}

int darwin_statfs(KernelTask *task, const GuestMemory *memory, uint64_t name, uint64_t output) {
    char pathname[DARWIN_PATH_MAX];
    int error = guest_copy_string(memory, name, pathname, sizeof(pathname));
    if (error) return error;
    if (!*pathname) return -LINUX_ENOENT;
    KernelPath path;
    KernelStat st = {0};
    error = kernel_path_resolve_stat(task->process->files, KERNEL_AT_FDCWD, pathname,
                                     KERNEL_PATH_FOLLOW, &path, &st);
    if (error) return error;
    const KernelMount *mount = path.mount;
    KernelStatfs status = {0};
    // A successful overlay probe already checked the path in this call.
    // Keep the normal existence check for misses and inconclusive probes.
    if (st.mode && mount->ops == &kernel_overlayfs_ops) {
        error = kernel_overlayfs_statfs_known(mount->fs, &status);
    } else {
        if (!st.mode && mount->ops->stat) (void)mount->ops->stat(mount->fs, path.node, path.rest, 0, &st);
        error = mount->ops->statfs ? mount->ops->statfs(mount->fs, path.node, path.rest, &status) : -LINUX_EOPNOTSUPP;
    }
    darwin_volume_identity(&st, mount);
    if (!error) {
        char storage[DARWIN_PATH_MAX];
        const char *on = mount->prefix;
        uint64_t dev = st.dev;
        if ((darwin_may_be_nested(mount, st.dev) || (!strcmp(mount->prefix, "/") && darwin_is_data_volume_path(pathname))) &&
            !kernel_path_guest_name(&path, pathname, sizeof(pathname)))
            on = darwin_volume_root(task->process->files, mount, pathname, st.dev, storage);
        // CarbonCore's FSNodeServer_PreWarmVolumeCache unconditionally mounts both "/" and
        // "/System/Volumes/Preboot/" and aborts if they report the same device id. On a
        // single-filesystem non-macOS rootfs, synthesize a distinct Preboot volume id.
        darwin_aux_volume_override(pathname, &on, &dev);
        error = darwin_put_statfs(memory, output, mount, on, &status, dev);
    }
    kernel_path_release(&path);
    return error;
}

int darwin_fstatfs(KernelTask *task, const GuestMemory *memory, int fd, uint64_t output) {
    KernelFiles *files = task->process->files;
    GuestFileDescription *file = guest_fd_acquire(files->table, fd);
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    KernelStatfs status = {.f_bsize = 4096, .f_frsize = 4096};
    KernelStat st = {0};
    if (resource->ops && resource->ops->stat) (void)resource->ops->stat(resource->metadata, &st);
    int error = resource->ops && resource->ops->statfs ? resource->ops->statfs(resource->metadata, &status) : 0;
    if (!error) {
        char pathname[DARWIN_PATH_MAX];
        const KernelMount *mount = NULL;
        if (kernel_files_describe_file_mount(files, resource, pathname, sizeof(pathname), &mount)) {
            mount = darwin_file_mount(files, resource);
            pathname[0] = 0;
        }
        darwin_volume_identity(&st, mount);
        char storage[DARWIN_PATH_MAX];
        const char *on = mount ? darwin_volume_root(files, mount, pathname, st.dev, storage) : NULL;
        uint64_t dev = st.dev;
        darwin_aux_volume_override(pathname, &on, &dev);
        error = darwin_put_statfs(memory, output, mount, on, &status, dev);
    }
    guest_file_release(file);
    return error;
}

typedef struct {
    const GuestMemory *memory;
    uint64_t output;
    size_t count, capacity;
    int nowait;
    uint64_t devices[KERNEL_MOUNT_MAX * 2];
    KernelStatfs overlay_status;
    DarwinVolumeCache *collect;
} DarwinMountList;

// CarbonCore's FileIDTree needs one entry per device. Explicit mounts take
// precedence over backing devices discovered beneath the same guest root.
static int darwin_append_mount(DarwinMountList *list, const KernelMount *mount, KernelFsNode node,
                               const char *rest, const char *name) {
    KernelStat st = {0};
    if (!mount->ops->stat || mount->ops->stat(mount->fs, node, rest, 1, &st) ||
        (st.mode & KERNEL_S_IFMT) != KERNEL_S_IFDIR) return 0;
    darwin_volume_identity(&st, mount);
    if (name && list->count && st.dev == list->devices[0]) {
        const char *synthetic_on = "/";
        darwin_aux_volume_override(name, &synthetic_on, &st.dev);
    }
    uint64_t dev_key = (name && !strcmp(name, "/System/Volumes/Data")) ? (st.dev ^ 1u) : st.dev;
    for (size_t i = 0; i < list->count; ++i)
        if (list->devices[i] == dev_key) return 0;
    if (list->output) {
        KernelStatfs status = {0};
        // NOWAIT must still enumerate a mount when its server cannot supply statistics.
        // All paths on the root overlay report space on the same upper.
        if (mount->ops == &kernel_overlayfs_ops && !strcmp(mount->prefix, "/") && list->count) {
            status = list->overlay_status;
        } else if (mount->ops->statfs && !(list->nowait && mount->ops->statfs_needs_server) &&
            mount->ops->statfs(mount->fs, node, rest, &status)) {
            if (!list->nowait) return 0;
            status = (KernelStatfs){0};
        }
        if (!list->count) list->overlay_status = status;
        int error = darwin_put_statfs(list->memory, list->output + list->count * sizeof(DarwinStatfs64),
                                      mount, name, &status, st.dev);
        if (error) return error;
    }
    list->devices[list->count++] = dev_key;
    DarwinVolumeCache *cache = list->collect;
    if (cache) {
        if (cache->count == sizeof(cache->entries) / sizeof(cache->entries[0]) ||
            strlen(name) >= sizeof(cache->entries[0].path)) {
            list->collect = NULL; // Never reuse a truncated scan.
        } else {
            cache->entries[cache->count].device = st.dev;
            strcpy(cache->entries[cache->count++].path, name);
        }
    }
    return 0;
}

// Darwin's auxiliary volumes can be mounted inside a single DirFs or
// overlay. Discover them through guest directory entries and path resolution
// so a whiteout, symlink or inaccessible directory cannot expose a lower mount.
static int darwin_system_volumes(KernelFiles *files, const KernelMount *root, DarwinMountList *list) {
    const char directory[] = "/System/Volumes";
    GuestFileDescription *dir;
    if (kernel_files_open(files, directory, KOPEN_DIRECTORY | KOPEN_NOFOLLOW, &dir)) {
        list->collect = NULL;
        return 0;
    }
    const GuestFdResource *resource = guest_file_resource(dir);
    int error = 0;
    unsigned char entries[2048];
    while (resource->ops && resource->ops->getdents && list->count < list->capacity && !error) {
        int64_t n = kernel_overlayfs_volume_dirents(resource, entries, sizeof(entries));
        if (n < 0) list->collect = NULL;
        if (n <= 0) break;
        for (size_t at = 0; at < (size_t)n && list->count < list->capacity;) {
            enum { LINUX_NAME = 19 };
            uint16_t length;
            if ((size_t)n - at <= LINUX_NAME) { error = -LINUX_EIO; break; }
            memcpy(&length, entries + at + 16, sizeof(length));
            if (length <= LINUX_NAME || length > (size_t)n - at) { error = -LINUX_EIO; break; }
            const char *leaf = (const char *)entries + at + LINUX_NAME;
            at += length;
            if (!memchr(leaf, 0, length - LINUX_NAME)) { error = -LINUX_EIO; break; }
            if (!*leaf || !strcmp(leaf, ".") || !strcmp(leaf, "..") || strchr(leaf, '/')) continue;
            char name[DARWIN_PATH_MAX];
            size_t size = strlen(leaf) + 1;
            if (size > sizeof(name) - sizeof(directory)) continue;
            memcpy(name, directory, sizeof(directory) - 1);
            name[sizeof(directory) - 1] = '/';
            memcpy(name + sizeof(directory), leaf, size);
            KernelPath path;
            if (kernel_path_resolve(files, KERNEL_AT_FDCWD, name, 0, &path)) continue;
            if (path.mount == root)
                error = darwin_append_mount(list, path.mount, path.node, path.rest, name);
            kernel_path_release(&path);
            if (error) break;
        }
    }
    guest_file_release(dir);
    return error;
}

// A count followed by a fetch is common. Do not serialize filesystem I/O
// on the Mach ABI lock or make another thread wait for a scan in progress.
static int darwin_auxiliary_mounts(KernelTask *task, const KernelMount *root, DarwinMountList *list) {
    KernelFiles *files = task->process->files;
    DarwinVolumeCache *cache = &kernel_darwin_state(task->process)->volume_cache;
    if (root->ops != &kernel_overlayfs_ops || files->fs->root.mount ||
        !list->count || __atomic_exchange_n(&cache->busy, 1, __ATOMIC_ACQUIRE))
        return darwin_system_volumes(files, root, list);

    const KernelCredentials *cred = kernel_task_cred(task);
    uint64_t generation = kernel_dcache_generation();
    int error = 0;
    if (list->nowait && cache->expires > kernel_clock_monotonic_ns() &&
        cache->generation == generation && cache->space == files->fs->space_seen &&
        cache->mount_id == files->fs->next_mountinfo_id && cache->root_device == list->devices[0] &&
        cache->uid == cred->fsuid && cache->gid == cred->fsgid) {
        for (unsigned i = 0; i < cache->count && list->count < list->capacity; ++i) {
            if (list->output) {
                error = darwin_put_statfs(list->memory, list->output + list->count * sizeof(DarwinStatfs64),
                                          root, cache->entries[i].path, &list->overlay_status, cache->entries[i].device);
                if (error) break;
            }
            ++list->count;
        }
    } else {
        cache->expires = 0;
        cache->count = 0;
        list->collect = cache;
        error = darwin_system_volumes(files, root, list);
        if (!error && list->collect && list->count < list->capacity && generation == kernel_dcache_generation()) {
            cache->generation = generation;
            cache->space = files->fs->space_seen;
            cache->mount_id = files->fs->next_mountinfo_id;
            cache->uid = cred->fsuid;
            cache->gid = cred->fsgid;
            cache->root_device = list->devices[0];
            // Bound staleness of mount changes outside the guest namespace.
            cache->expires = kernel_clock_monotonic_ns() + 200000000;
        }
    }
    __atomic_store_n(&cache->busy, 0, __ATOMIC_RELEASE);
    return error;
}

int64_t darwin_getfsstat(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    enum { MNT_WAIT = 1, MNT_NOWAIT = 2, MNT_DWAIT = 4 };
    KernelFiles *files = task->process->files;
    const int32_t length = (int32_t)args[1];
    const int nowait = (args[2] & (MNT_WAIT | MNT_NOWAIT | MNT_DWAIT)) == MNT_NOWAIT;
    if (!files || !files->fs) return -LINUX_ENOSYS;
    if (length < 0 || !guest_user_range((GuestAddress){args[0]}, args[0] ? (size_t)length : 0))
        return -LINUX_EINVAL;
    KernelPath root;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, "/", KERNEL_PATH_FOLLOW, &root);
    if (error) return error;
    DarwinMountList list = {.memory = memory, .output = args[0], .nowait = nowait};
    list.capacity = sizeof(list.devices) / sizeof(list.devices[0]);
    if (list.output && (size_t)length / sizeof(DarwinStatfs64) < list.capacity)
        list.capacity = (size_t)length / sizeof(DarwinStatfs64);
    const char *prefix = files->fs->root.path;
    const size_t prefix_length = strlen(prefix);
    for (int pass = 0; pass < 2 && !error; ++pass) {
        for (unsigned i = 0; i < files->fs->mount_count && list.count < list.capacity; ++i) {
            const KernelMount *mount = &files->fs->mounts[i];
            if (mount->detached) continue;
            if ((pass == 0) != (mount == root.mount)) continue;
            const char *name = mount->prefix;
            if (mount == root.mount) {
                name = "/";
            } else if (prefix_length > 1) {
                if (strncmp(name, prefix, prefix_length) || name[prefix_length] != '/') continue;
                name += prefix_length;
            }
            KernelFsNode node = mount == root.mount ? root.node : mount->root;
            const char *rest = mount == root.mount ? root.rest : "";
            error = darwin_append_mount(&list, mount, node, rest, name);
            if (error) break;
        }
    }
    if (!error && list.count < list.capacity)
        error = darwin_auxiliary_mounts(task, root.mount, &list);
    kernel_path_release(&root);
    return error ? error : (int64_t)list.count;
}

static int64_t darwin_dirents(const GuestFdResource *resource, const GuestMemory *memory,
                              uint64_t output, size_t capacity, int64_t position) {
    enum { LINUX_NAME = 19, DARWIN_RECORD_BASE = 24 };
    const KernelFileOps *ops = resource->ops;
    unsigned char entries[8192];
    int64_t read = kernel_overlayfs_volume_dirents(resource, entries, sizeof(entries));
    if (read <= 0) return read;
    unsigned char out_buf[8192];
    size_t out_used = 0;
    size_t at = 0, written = 0;
    int error = 0;
    while (at < (size_t)read) {
        const unsigned char *entry = entries + at;
        uint16_t record_length;
        if ((size_t)read - at <= LINUX_NAME) { error = -LINUX_EIO; break; }
        memcpy(&record_length, entry + 16, sizeof(record_length));
        if (record_length <= LINUX_NAME || record_length > (size_t)read - at) { error = -LINUX_EIO; break; }
        const char *name = (const char *)entry + LINUX_NAME;
        size_t available = record_length - LINUX_NAME;
        size_t name_length = strnlen(name, available);
        if (name_length == available || name_length >= DARWIN_PATH_MAX) { error = -LINUX_EIO; break; }
        uint16_t size = (uint16_t)((DARWIN_RECORD_BASE + name_length + 1 + 7) & ~7u);
        if (size > capacity - written) { if (!written) error = -LINUX_EINVAL; break; }
        if (out_used + size > sizeof(out_buf)) {
            error = guest_copy_out(memory, output + written - out_used, out_buf, out_used);
            if (error) break;
            out_used = 0;
        }
        unsigned char *record = out_buf + out_used;
        uint16_t length = (uint16_t)name_length;
        memcpy(record, entry, 16); // inode and next directory position
        memcpy(record + 16, &size, sizeof(size));
        memcpy(record + 18, &length, sizeof(length));
        record[20] = entry[18];
        memcpy(record + 21, name, name_length);
        memset(record + 21 + name_length, 0, size - (21 + name_length));
        out_used += size;
        memcpy(&position, entry + 8, sizeof(position));
        at += record_length;
        written += size;
    }
    if (!error && out_used > 0)
        error = guest_copy_out(memory, output + written - out_used, out_buf, out_used);
    if (at < (size_t)read) {
        int64_t seek = ops->lseek(resource->metadata, position, 0);
        if (seek < 0) return seek;
    }
    return error ? error : (int64_t)written;
}

int64_t darwin_getdirentries64(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    const int extended = args[2] >= 1024;
    uint64_t capacity = args[2] - (extended ? sizeof(uint32_t) : 0);
    if (!capacity || args[1] > UINT64_MAX - args[2]) return -LINUX_EINVAL;
    GuestFileDescription *file = guest_fd_acquire(task->process->files->table, (int)args[0]);
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    int64_t result = -LINUX_ENOTDIR;
    if (resource->ops && resource->ops->getdents && resource->ops->lseek) {
        guest_file_position_lock(file);
        int64_t position = resource->ops->lseek(resource->metadata, 0, 1);
        result = position < 0 ? position : darwin_dirents(resource, memory, args[1], (size_t)capacity, position);
        guest_file_position_unlock(file);
        if (result >= 0) {
            int error = guest_copy_out(memory, args[3], &position, sizeof(position));
            uint32_t flags = result == 0 ? 1 : 0; // GETDIRENTRIES64_EOF
            if (!error && extended) error = guest_copy_out(memory, args[1] + capacity, &flags, sizeof(flags));
            if (error) result = error;
        }
    }
    guest_file_release(file);
    return result;
}

int64_t darwin_utimes(KernelTask *task, const GuestMemory *memory, uint64_t object,
                             uint64_t address, int by_fd) {
    struct { int64_t sec; int32_t usec, pad; } input[2];
    KernelTimespec times[2];
    if (address) {
        if (guest_copy_in(memory, address, input, sizeof(input))) return -LINUX_EFAULT;
        for (unsigned i = 0; i < 2; ++i) {
            if (input[i].usec < 0 || input[i].usec >= 1000000) return -LINUX_EINVAL;
            times[i] = (KernelTimespec){input[i].sec, (int64_t)input[i].usec * 1000};
        }
    }
    return kernel_files_set_times(task->process->files, memory, by_fd ? (int)object : KERNEL_AT_FDCWD,
                                  by_fd ? 0 : object, 0, address ? times : NULL);
}

int64_t darwin_chflags_at(KernelTask *task, int dirfd, uint64_t path_addr, uint32_t flags, int nofollow) {
    char path[DARWIN_PATH_MAX];
    int error = guest_copy_string(task->process->memory, path_addr, path, sizeof(path));
    if (error) return error;
    if (dirfd == DARWIN_AT_FDCWD) dirfd = KERNEL_AT_FDCWD;
    return darwin_apply_file_flags(task, dirfd, path, flags, nofollow);
}

enum {
    DARWIN_CMN_FLAGS = 0x00040000u,
    DARWIN_CMN_BKUPTIME = 0x00002000u,
    DARWIN_CMN_FNDRINFO = 0x00004000u,
    DARWIN_CMN_EXTENDED_SECURITY = 0x00400000u,
    DARWIN_CMN_UUID = 0x00800000u,
    DARWIN_CMN_GRPUUID = 0x01000000u,
    DARWIN_CMN_ADDEDTIME = 0x10000000u,
    DARWIN_CMN_DATA_PROTECT_FLAGS = 0x40000000u,
    DARWIN_CMN_SETMASK = 0x51c7ff00u,
    DARWIN_FSOPT_NOINMEMUPDATE = 0x00000002u,
    DARWIN_FSOPT_NOFOLLOW_ANY = 0x00000800u,
};

int64_t darwin_setattrlist(KernelTask *task, const GuestMemory *memory, int fd,
                                 uint64_t path, const uint64_t attributes[4]) {
    DarwinAttrList request;
    if (guest_copy_in(memory, attributes[0], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.count != 5) return -LINUX_EINVAL;
    uint64_t options = attributes[3];
    if (request.volume || request.directory || request.file || request.fork ||
        (request.common & ~DARWIN_CMN_SETMASK) ||
        (options & ~(uint64_t)(DARWIN_FSOPT_NOFOLLOW | DARWIN_FSOPT_NOINMEMUPDATE |
                               DARWIN_FSOPT_NOFOLLOW_ANY))) {
        return -LINUX_EOPNOTSUPP;
    }

    uint64_t buf_addr = attributes[1];
    uint64_t buf_size = attributes[2];
    uint64_t cursor = 0;
    int nofollow = !!(options & (DARWIN_FSOPT_NOFOLLOW | DARWIN_FSOPT_NOFOLLOW_ANY));
    uint64_t at_flags = nofollow ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;

    int has_times = 0;
    KernelTimespec times[2] = {{0, KERNEL_UTIME_OMIT}, {0, KERNEL_UTIME_OMIT}};
    int has_owner = 0, has_group = 0, has_mode = 0, has_flags = 0;
    uint32_t owner_id = UINT32_MAX, group_id = UINT32_MAX, access_mask = 0, file_flags = 0;

    // XNU packs attributes in ascending bit order with no padding between fields.
    if (request.common & 0x00000100u) { // ATTR_CMN_SCRIPT
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        cursor += 4;
    }
    static const uint32_t time_bits[5] = {
        0x00000200u, // ATTR_CMN_CRTIME
        0x00000400u, // ATTR_CMN_MODTIME
        0x00000800u, // ATTR_CMN_CHGTIME
        0x00001000u, // ATTR_CMN_ACCTIME
        DARWIN_CMN_BKUPTIME,
    };
    for (unsigned i = 0; i < 5; ++i) {
        if (!(request.common & time_bits[i])) continue;
        if (buf_size - cursor < sizeof(DarwinTimespec)) return -LINUX_EINVAL;
        DarwinTimespec ts;
        if (guest_copy_in(memory, buf_addr + cursor, &ts, sizeof(ts))) return -LINUX_EFAULT;
        if (ts.nsec < 0 || ts.nsec >= 1000000000) return -LINUX_EINVAL;
        cursor += sizeof(ts);
        if (time_bits[i] == DARWIN_ATTR_CMN_MODTIME) {
            times[1] = (KernelTimespec){ts.sec, ts.nsec};
            has_times = 1;
        } else if (time_bits[i] == DARWIN_ATTR_CMN_ACCTIME) {
            times[0] = (KernelTimespec){ts.sec, ts.nsec};
            has_times = 1;
        }
    }
    if (request.common & DARWIN_CMN_FNDRINFO) {
        if (buf_size - cursor < 32) return -LINUX_EINVAL;
        cursor += 32;
    }
    if (request.common & 0x00008000u) { // ATTR_CMN_OWNERID
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &owner_id, sizeof(owner_id))) return -LINUX_EFAULT;
        cursor += 4;
        has_owner = 1;
    }
    if (request.common & 0x00010000u) { // ATTR_CMN_GRPID
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &group_id, sizeof(group_id))) return -LINUX_EFAULT;
        cursor += 4;
        has_group = 1;
    }
    if (request.common & 0x00020000u) { // ATTR_CMN_ACCESSMASK
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &access_mask, sizeof(access_mask))) return -LINUX_EFAULT;
        cursor += 4;
        has_mode = 1;
    }
    if (request.common & DARWIN_CMN_FLAGS) {
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &file_flags, sizeof(file_flags))) return -LINUX_EFAULT;
        cursor += 4;
        has_flags = 1;
    }
    if (request.common & DARWIN_CMN_EXTENDED_SECURITY) {
        struct { int32_t offset; uint32_t length; } ref;
        if (buf_size - cursor < sizeof(ref)) return -LINUX_EINVAL;
        if (guest_copy_in(memory, buf_addr + cursor, &ref, sizeof(ref))) return -LINUX_EFAULT;
        if (ref.length > 0 &&
            (ref.offset < 0 || (uint64_t)ref.offset > buf_size - cursor ||
             ref.length > buf_size - cursor - (uint64_t)ref.offset)) {
            return -LINUX_EINVAL;
        }
        cursor += sizeof(ref);
    }
    if (request.common & DARWIN_CMN_UUID) {
        if (buf_size - cursor < 16) return -LINUX_EINVAL;
        cursor += 16;
    }
    if (request.common & DARWIN_CMN_GRPUUID) {
        if (buf_size - cursor < 16) return -LINUX_EINVAL;
        cursor += 16;
    }
    if (request.common & DARWIN_CMN_ADDEDTIME) {
        if (buf_size - cursor < sizeof(DarwinTimespec)) return -LINUX_EINVAL;
        DarwinTimespec ts;
        if (guest_copy_in(memory, buf_addr + cursor, &ts, sizeof(ts))) return -LINUX_EFAULT;
        if (ts.nsec < 0 || ts.nsec >= 1000000000) return -LINUX_EINVAL;
        cursor += sizeof(ts);
    }
    if (request.common & DARWIN_CMN_DATA_PROTECT_FLAGS) {
        if (buf_size - cursor < 4) return -LINUX_EINVAL;
    }

    int applied = 0;
    if (has_owner || has_group) {
        int64_t error = path
            ? kernel_files_operation(task->process->files, memory, KFILE_FCHOWNAT,
                                     (const uint64_t[6]){(uint64_t)(int64_t)fd, path, owner_id, group_id, at_flags})
            : kernel_files_operation(task->process->files, memory, KFILE_FCHOWN,
                                     (const uint64_t[6]){(uint64_t)(int64_t)fd, owner_id, group_id});
        if (error) return error;
        applied = 1;
    }
    if (has_mode) {
        int64_t error = path
            ? kernel_files_operation(task->process->files, memory, KFILE_FCHMODAT,
                                     (const uint64_t[6]){(uint64_t)(int64_t)fd, path, access_mask & 07777u, at_flags})
            : kernel_files_operation(task->process->files, memory, KFILE_FCHMOD,
                                     (const uint64_t[6]){(uint64_t)(int64_t)fd, access_mask & 07777u});
        if (error) return error;
        applied = 1;
    }
    if (has_flags) {
        int64_t error = path ? darwin_chflags_at(task, fd, path, file_flags, nofollow)
                             : darwin_fchflags(task, fd, file_flags);
        if (error) return error;
        applied = 1;
    }
    if (has_times || !applied) {
        return kernel_files_set_times(task->process->files, memory, fd, path, at_flags, times);
    }
    return 0;
}

enum {
    DARWIN_CMN_NAME = 0x00000001u,
    DARWIN_CMN_DEVID = 0x00000002u,
    DARWIN_CMN_FSID = 0x00000004u,
    DARWIN_CMN_OBJTYPE = 0x00000008u,
    DARWIN_CMN_OBJTAG = 0x00000010u,
    DARWIN_CMN_OBJID = 0x00000020u,
    DARWIN_CMN_OBJPERMANENTID = 0x00000040u,
    DARWIN_CMN_PAROBJID = 0x00000080u,
    DARWIN_CMN_SCRIPT = 0x00000100u,
    DARWIN_CMN_CRTIME = 0x00000200u,
    DARWIN_CMN_MODTIME = 0x00000400u,
    DARWIN_CMN_CHGTIME = 0x00000800u,
    DARWIN_CMN_ACCTIME = 0x00001000u,
    DARWIN_CMN_OWNERID = 0x00008000u,
    DARWIN_CMN_GRPID = 0x00010000u,
    DARWIN_CMN_ACCESSMASK = 0x00020000u,
    DARWIN_CMN_USERACCESS = 0x00200000u,
    DARWIN_CMN_FILEID = 0x02000000u,
    DARWIN_CMN_FULLPATH = 0x08000000u,
    DARWIN_CMN_ERROR = 0x20000000u,
    DARWIN_CMN_RETURNED_ATTRS = 0x80000000u,
    DARWIN_CMN_SUPPORTED = DARWIN_CMN_NAME | DARWIN_CMN_DEVID | DARWIN_CMN_FSID | DARWIN_CMN_OBJTYPE |
                           DARWIN_CMN_OBJID | DARWIN_CMN_OBJPERMANENTID | DARWIN_CMN_CRTIME | DARWIN_CMN_MODTIME |
                           DARWIN_CMN_CHGTIME | DARWIN_CMN_ACCTIME | DARWIN_CMN_OWNERID | DARWIN_CMN_GRPID |
                           DARWIN_CMN_ACCESSMASK | DARWIN_CMN_FLAGS | DARWIN_CMN_USERACCESS | DARWIN_CMN_FILEID |
                           DARWIN_CMN_FULLPATH | DARWIN_CMN_RETURNED_ATTRS,

    DARWIN_DIR_LINKCOUNT = 0x00000001u,
    DARWIN_DIR_MOUNTSTATUS = 0x00000004u,
    DARWIN_DIR_ALLOCSIZE = 0x00000008u,
    DARWIN_DIR_IOBLOCKSIZE = 0x00000010u,
    DARWIN_DIR_DATALENGTH = 0x00000020u,
    DARWIN_DIR_SUPPORTED = DARWIN_DIR_LINKCOUNT | DARWIN_DIR_MOUNTSTATUS | DARWIN_DIR_ALLOCSIZE |
                           DARWIN_DIR_IOBLOCKSIZE | DARWIN_DIR_DATALENGTH,
    DARWIN_FILE_LINKCOUNT = 0x00000001u,
    DARWIN_FILE_TOTALSIZE = 0x00000002u,
    DARWIN_FILE_ALLOCSIZE = 0x00000004u,
    DARWIN_FILE_IOBLOCKSIZE = 0x00000008u,
    DARWIN_FILE_DEVTYPE = 0x00000020u,
    DARWIN_FILE_DATALENGTH = 0x00000200u,
    DARWIN_FILE_DATAALLOCSIZE = 0x00000400u,
    DARWIN_FILE_RSRCLENGTH = 0x00001000u,
    DARWIN_FILE_RSRCALLOCSIZE = 0x00002000u,
    DARWIN_FILE_SUPPORTED = DARWIN_FILE_LINKCOUNT | DARWIN_FILE_TOTALSIZE | DARWIN_FILE_ALLOCSIZE |
                            DARWIN_FILE_IOBLOCKSIZE | DARWIN_FILE_DEVTYPE | DARWIN_FILE_DATALENGTH |
                            DARWIN_FILE_DATAALLOCSIZE | DARWIN_FILE_RSRCLENGTH | DARWIN_FILE_RSRCALLOCSIZE,
    DARWIN_VOL_FSTYPE = 0x00000001u,
    DARWIN_VOL_SIGNATURE = 0x00000002u,
    DARWIN_VOL_SIZE = 0x00000004u,
    DARWIN_VOL_SPACEFREE = 0x00000008u,
    DARWIN_VOL_SPACEAVAIL = 0x00000010u,
    DARWIN_VOL_MINALLOCATION = 0x00000020u,
    DARWIN_VOL_ALLOCATIONCLUMP = 0x00000040u,
    DARWIN_VOL_IOBLOCKSIZE = 0x00000080u,
    DARWIN_VOL_OBJCOUNT = 0x00000100u,
    DARWIN_VOL_FILECOUNT = 0x00000200u,
    DARWIN_VOL_DIRCOUNT = 0x00000400u,
    DARWIN_VOL_MAXOBJCOUNT = 0x00000800u,
    DARWIN_VOL_MOUNTPOINT = 0x00001000u,
    DARWIN_VOL_NAME = 0x00002000u,
    DARWIN_VOL_MOUNTFLAGS = 0x00004000u,
    DARWIN_VOL_MOUNTEDDEVICE = 0x00008000u,
    DARWIN_VOL_ENCODINGSUSED = 0x00010000u,
    DARWIN_VOL_CAPABILITIES = 0x00020000u,
    DARWIN_VOL_UUID = 0x00040000u,
    DARWIN_VOL_MOUNTEXTFLAGS = 0x00080000u,
    DARWIN_VOL_FSTYPENAME = 0x00100000u,
    DARWIN_VOL_FSSUBTYPE = 0x00200000u,
    DARWIN_VOL_OWNER = 0x00400000u,
    DARWIN_VOL_SPACEUSED = 0x00800000u,
    DARWIN_VOL_QUOTA_SIZE = 0x10000000u,
    DARWIN_VOL_RESERVED_SIZE = 0x20000000u,
    DARWIN_VOL_ATTRIBUTES = 0x40000000u,
    DARWIN_VOL_INFO = 0x80000000u,
    DARWIN_VOL_SUPPORTED = DARWIN_VOL_FSTYPE | DARWIN_VOL_SIGNATURE | DARWIN_VOL_SIZE | DARWIN_VOL_SPACEFREE |
                           DARWIN_VOL_SPACEAVAIL | DARWIN_VOL_MINALLOCATION | DARWIN_VOL_ALLOCATIONCLUMP |
                           DARWIN_VOL_IOBLOCKSIZE | DARWIN_VOL_OBJCOUNT | DARWIN_VOL_FILECOUNT | DARWIN_VOL_DIRCOUNT |
                           DARWIN_VOL_MAXOBJCOUNT | DARWIN_VOL_MOUNTPOINT | DARWIN_VOL_NAME | DARWIN_VOL_MOUNTFLAGS |
                           DARWIN_VOL_MOUNTEDDEVICE | DARWIN_VOL_ENCODINGSUSED | DARWIN_VOL_CAPABILITIES |
                           DARWIN_VOL_UUID | DARWIN_VOL_MOUNTEXTFLAGS | DARWIN_VOL_FSTYPENAME | DARWIN_VOL_FSSUBTYPE |
                           DARWIN_VOL_OWNER | DARWIN_VOL_SPACEUSED | DARWIN_VOL_QUOTA_SIZE | DARWIN_VOL_RESERVED_SIZE |
                           DARWIN_VOL_ATTRIBUTES | DARWIN_VOL_INFO,
};

static void darwin_attrlist_pack_str(uint8_t *out, size_t *pos, size_t cap, size_t ref_pos, const char *str) {
    if (!ref_pos) return;
    if (!str) str = "";
    size_t len = strlen(str) + 1;
    if (*pos + len > cap) len = cap > *pos ? cap - *pos : 0;
    int32_t off = (int32_t)(*pos - ref_pos);
    uint32_t ulen = (uint32_t)len;
    memcpy(out + ref_pos, &off, 4);
    memcpy(out + ref_pos + 4, &ulen, 4);
    if (len) {
        memcpy(out + *pos, str, len);
        out[*pos + len - 1] = '\0';
    }
    *pos += (len + 3u) & ~3u;
}

static uint32_t darwin_vtype_from_mode(uint32_t mode) {
    static const uint8_t vtypes[16] = {
        [010] = 1, [004] = 2, [006] = 3, [002] = 4, [012] = 5, [014] = 6, [001] = 7,
    };
    return vtypes[(mode >> 12) & 017];
}

static void darwin_pack_cmn_times_owners(uint8_t *out, size_t *pos, uint32_t cmn,
                                         const KernelStat *st, int vol) {
    if (cmn & DARWIN_CMN_OBJTYPE) {
        uint32_t objtype = vol ? 0 : darwin_vtype_from_mode(st->mode);
        memcpy(out + *pos, &objtype, 4);
        *pos += 4;
    }
    if (cmn & DARWIN_CMN_OBJID) {
        uint32_t objid[2] = {(uint32_t)st->ino, (uint32_t)(st->ino >> 32)};
        if (!vol) memcpy(out + *pos, objid, 8);
        *pos += 8;
    }
    if (cmn & DARWIN_CMN_OBJPERMANENTID) {
        uint32_t objid[2] = {(uint32_t)st->ino, (uint32_t)(st->ino >> 32)};
        if (!vol) memcpy(out + *pos, objid, 8);
        *pos += 8;
    }
    // Legacy volume records reserve zeroed object slots and use the
    // Unicode text encoding. Neither field describes a directory entry.
    if (cmn & DARWIN_CMN_PAROBJID) *pos += 8;
    if (cmn & DARWIN_CMN_SCRIPT) {
        uint32_t encoding = 0x7e;
        memcpy(out + *pos, &encoding, sizeof(encoding));
        *pos += sizeof(encoding);
    }
    if (cmn & DARWIN_CMN_CRTIME) {
        DarwinTimespec ts = {st->btime.sec, st->btime.nsec};
        memcpy(out + *pos, &ts, sizeof(ts));
        *pos += sizeof(ts);
    }
    if (cmn & DARWIN_CMN_MODTIME) {
        DarwinTimespec ts = {st->mtime.sec, st->mtime.nsec};
        memcpy(out + *pos, &ts, sizeof(ts));
        *pos += sizeof(ts);
    }
    if (cmn & DARWIN_CMN_CHGTIME) {
        DarwinTimespec ts = {st->ctime.sec, st->ctime.nsec};
        memcpy(out + *pos, &ts, sizeof(ts));
        *pos += sizeof(ts);
    }
    if (cmn & DARWIN_CMN_ACCTIME) {
        DarwinTimespec ts = {st->atime.sec, st->atime.nsec};
        memcpy(out + *pos, &ts, sizeof(ts));
        *pos += sizeof(ts);
    }
    if (cmn & DARWIN_CMN_OWNERID) { uint32_t uid = st->uid; memcpy(out + *pos, &uid, 4); *pos += 4; }
    if (cmn & DARWIN_CMN_GRPID) { uint32_t gid = st->gid; memcpy(out + *pos, &gid, 4); *pos += 4; }
}

static size_t darwin_pack_device(uint8_t *out, uint32_t cmn, uint32_t dev, const KernelMount *owner) {
    size_t pos = 0;
    if (cmn & DARWIN_CMN_DEVID) {
        memcpy(out, &dev, sizeof(dev));
        pos += sizeof(dev);
    }
    if (cmn & DARWIN_CMN_FSID) {
        const char *on = owner ? owner->prefix : "/";
        uint32_t fsid[2] = {dev, darwin_mount_type(owner, on)};
        memcpy(out + pos, fsid, sizeof(fsid));
        pos += sizeof(fsid);
    }
    return pos;
}

static uint32_t darwin_user_access(const KernelTask *task, const KernelStat *st) {
    const KernelCredentials *cred = kernel_task_cred(task);
    uint32_t mode = st->mode;
    int is_dir = (mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR;
    if (cred->euid == 0) {
        return 4u | 2u | ((is_dir || (mode & 0111u)) ? 1u : 0u);
    }
    uint32_t shift = (cred->euid == st->uid) ? 6u : ((cred->egid == st->gid) ? 3u : 0u);
    return (mode >> shift) & 7u;
}

static int darwin_pack_attrlist(const KernelTask *task, KernelFiles *files, const DarwinHost *darwin,
                                const GuestMemory *memory,
                                const GuestFileDescription *file, const char *path_hint,
                                const KernelStat *st, const char *fullpath, const KernelMount *owner,
                                uint32_t cmn, uint32_t vol, uint32_t dir, uint32_t file_attrs,
                                uint64_t buffer, size_t capacity,
                                uint64_t options) {
    enum { REPORT_FULLSIZE = 4, PACK_INVAL_ATTRS = 8 };
    uint8_t out[384 + 3 * DARWIN_PATH_MAX];
    memset(out, 0, sizeof(out));
    size_t pos = sizeof(uint32_t);
    size_t name_ref_pos = 0, full_ref_pos = 0;
    size_t mnt_ref_pos = 0, vname_ref_pos = 0, mdev_ref_pos = 0, fstype_ref_pos = 0;

    if ((st->mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR) file_attrs = 0;
    else dir = 0;
    size_t padding = 0;
    if (cmn & DARWIN_CMN_RETURNED_ATTRS) {
        uint32_t ret_attrs[5] = {cmn, vol & ~DARWIN_VOL_INFO, dir, file_attrs, 0};
        // Volume records reserve legacy slots even when their bits are
        // absent from the returned mask. Without PACK_INVAL_ATTRS the
        // following fields move up and the unused space trails the record.
        if (vol) {
            ret_attrs[0] &= ~(DARWIN_CMN_OBJTYPE | DARWIN_CMN_OBJID | DARWIN_CMN_OBJPERMANENTID | DARWIN_CMN_PAROBJID);
            ret_attrs[1] &= ~DARWIN_VOL_ENCODINGSUSED;
            if (!(options & PACK_INVAL_ATTRS)) {
                if (cmn & DARWIN_CMN_OBJTYPE) padding += 4;
                if (cmn & DARWIN_CMN_OBJID) padding += 8;
                if (cmn & DARWIN_CMN_OBJPERMANENTID) padding += 8;
                if (cmn & DARWIN_CMN_PAROBJID) padding += 8;
                if (vol & DARWIN_VOL_ENCODINGSUSED) padding += 8;
                cmn = ret_attrs[0];
                vol &= ~DARWIN_VOL_ENCODINGSUSED;
            }
        }
        memcpy(out + pos, ret_attrs, sizeof(ret_attrs));
        pos += sizeof(ret_attrs);
    }
    if (cmn & DARWIN_CMN_NAME) { name_ref_pos = pos; pos += 8; }
    pos += darwin_pack_device(out + pos, cmn, (uint32_t)st->dev, owner);
    darwin_pack_cmn_times_owners(out, &pos, cmn, st, vol != 0);
    char volume_root[DARWIN_PATH_MAX];
    const char *mounted_on = "/";
    const char *vol_name = "Macintosh HD";
    char mdev_buf[32];
    const char *mounted_from = "/dev/disk1s1";
    const char *fstype_name = "apfs";

    const KernelMount *mount = NULL;
    const char *rest = NULL;
    KernelStat root = {0};
    const KernelStat *access = st;
    const char *lookup_path = NULL;
    if (vol) {
        lookup_path = (fullpath && *fullpath) ? fullpath : (path_hint && *path_hint ? path_hint : "/");
        if (files) mount = kernel_files_find_mount(files, lookup_path, &rest);
        // Some generated descriptors have an owner but no printable path.
        // Their fallback name "/" must not supply the boot volume's UUID.
        if (owner && owner != mount) {
            mount = owner;
            lookup_path = owner->prefix;
            rest = "";
        }
        mounted_on = darwin_volume_root(files, mount, lookup_path, st->dev, volume_root);
        if ((cmn & (DARWIN_CMN_ACCESSMASK | DARWIN_CMN_FLAGS | DARWIN_CMN_USERACCESS)) && strcmp(mounted_on, lookup_path)) {
            // Volume mode and flags belong to the mount point, even for a
            // query issued on a regular file below it.
            char path[KERNEL_PATH_MAX];
            size_t length = strlen(mounted_on);
            if (length >= sizeof(path)) return -LINUX_ENAMETOOLONG;
            memcpy(path, mounted_on, length + 1);
            int error = kernel_files_stat_named(files, KERNEL_AT_FDCWD, path, 0, &root, NULL, NULL, 0);
            if (error) return error;
            access = &root;
        }
    }
    if (cmn & DARWIN_CMN_ACCESSMASK) { uint32_t mode = access->mode; memcpy(out + pos, &mode, 4); pos += 4; }
    if (cmn & DARWIN_CMN_FLAGS) {
        uint32_t flags = darwin_directory_flags(access->file_flags);
        memcpy(out + pos, &flags, 4);
        pos += 4;
    }
    if (cmn & DARWIN_CMN_USERACCESS) {
        uint32_t ua = task ? darwin_user_access(task, access) : 0;
        if (mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) ua &= ~2u;
        memcpy(out + pos, &ua, 4);
        pos += 4;
    }
    if (cmn & DARWIN_CMN_FILEID) { uint64_t ino = st->ino; memcpy(out + pos, &ino, 8); pos += 8; }
    if (cmn & DARWIN_CMN_FULLPATH) { full_ref_pos = pos; pos += 8; }

    if (vol) {
        const GuestFdResource *resource = file ? guest_file_resource(file) : NULL;
        const int is_apfs = darwin_mount_type(mount, mounted_on) == 22u;
        fstype_name = is_apfs ? "apfs" : "vmia";
        mounted_from = is_apfs ? darwin_apfs_device_name(mounted_on, mdev_buf) : fstype_name;
        if (strcmp(mounted_on, "/") != 0) {
            const char *s = strrchr(mounted_on, '/');
            vol_name = (s && s[1]) ? s + 1 : mounted_on;
        }
        KernelStatfs sfs = {0};
        // Avoid a file server round trip for capability and identity queries.
        if (vol & (DARWIN_VOL_SIZE | DARWIN_VOL_SPACEFREE | DARWIN_VOL_SPACEAVAIL | DARWIN_VOL_SPACEUSED |
                   DARWIN_VOL_MINALLOCATION | DARWIN_VOL_ALLOCATIONCLUMP | DARWIN_VOL_IOBLOCKSIZE |
                   DARWIN_VOL_OBJCOUNT | DARWIN_VOL_FILECOUNT)) {
            if (resource && resource->ops && resource->ops->statfs) {
                (void)resource->ops->statfs(resource->metadata, &sfs);
            } else if (mount && mount->ops && mount->ops->statfs) {
                (void)mount->ops->statfs(mount->fs, mount->root, rest ? rest : "", &sfs);
            }
        }
        uint64_t bsize = darwin_allocation_size(&sfs);
        uint64_t iosize = sfs.f_bsize > 0 ? (uint64_t)sfs.f_bsize : bsize;
        int64_t vol_size = (int64_t)(sfs.f_blocks * bsize);
        int64_t vol_free = (int64_t)(sfs.f_bfree * bsize);
        int64_t vol_avail = (int64_t)(sfs.f_bavail * bsize);
        int64_t vol_used = sfs.f_blocks >= sfs.f_bfree ? (int64_t)((sfs.f_blocks - sfs.f_bfree) * bsize) : 0;

        DarwinFileVolume volume = {0};
        if (vol & (DARWIN_VOL_MOUNTFLAGS | DARWIN_VOL_CAPABILITIES)) {
            int error = (darwin && darwin->file_volume && resource)
                            ? darwin->file_volume(resource, &volume)
                            : -LINUX_EOPNOTSUPP;
            if (error == -LINUX_EOPNOTSUPP) {
                if (mount && (mount->flags & KERNEL_MOUNT_READ_ONLY)) volume.mount_flags |= DARWIN_MNT_RDONLY;
                if (lookup_path &&
                    (!strcmp(lookup_path, "/") ||
                     (!strncmp(lookup_path, "/System/", 8) && !darwin_is_system_volume_path(lookup_path)))) {
                    volume.mount_flags |= DARWIN_MNT_RDONLY | DARWIN_MNT_ROOTFS;
                    volume.volume_format = volume.volume_format_valid = DARWIN_VOL_CAP_FMT_SEALED;
                }
            } else if (error) {
                return error;
            }
            volume.mount_flags |= DARWIN_MNT_LOCAL | (is_apfs ? DARWIN_MNT_DOVOLFS : DARWIN_MNT_DONTBROWSE);
            if (!strcmp(mounted_on, "/")) volume.mount_flags |= DARWIN_MNT_ROOTFS;
            if (darwin_is_system_volume_path(mounted_on)) {
                volume.mount_flags |= DARWIN_MNT_DONTBROWSE;
                volume.mount_flags &= ~DARWIN_MNT_ROOTFS;
            }
        }

        // XNU bsd/vfs/vfs_attrlist.c packs ATTR_VOL_SPACEUSED right after ATTR_VOL_SPACEAVAIL,
        // and packs ATTR_VOL_QUOTA_SIZE / RESERVED_SIZE / ATTRIBUTES before FSTYPENAME / FSSUBTYPE / OWNER.
        if (vol & DARWIN_VOL_FSTYPE) { uint32_t v = is_apfs ? 22u : 0u; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_SIGNATURE) { uint32_t v = is_apfs ? 0x4244u : 0x482bu; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_SIZE) { memcpy(out + pos, &vol_size, 8); pos += 8; }
        if (vol & DARWIN_VOL_SPACEFREE) { memcpy(out + pos, &vol_free, 8); pos += 8; }
        if (vol & DARWIN_VOL_SPACEAVAIL) { memcpy(out + pos, &vol_avail, 8); pos += 8; }
        if (vol & DARWIN_VOL_SPACEUSED) { memcpy(out + pos, &vol_used, 8); pos += 8; }
        if (vol & DARWIN_VOL_MINALLOCATION) { int64_t v = (int64_t)bsize; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_ALLOCATIONCLUMP) { int64_t v = (int64_t)bsize; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_IOBLOCKSIZE) { uint32_t v = (uint32_t)iosize; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_OBJCOUNT) { uint32_t v = (uint32_t)sfs.f_files; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_FILECOUNT) { uint32_t v = (uint32_t)sfs.f_files; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_DIRCOUNT) { uint32_t v = 0; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_MAXOBJCOUNT) { uint32_t v = UINT32_MAX; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_MOUNTPOINT) { mnt_ref_pos = pos; pos += 8; }
        if (vol & DARWIN_VOL_NAME) { vname_ref_pos = pos; pos += 8; }
        if (vol & DARWIN_VOL_MOUNTFLAGS) { memcpy(out + pos, &volume.mount_flags, 4); pos += 4; }
        if (vol & DARWIN_VOL_MOUNTEDDEVICE) { mdev_ref_pos = pos; pos += 8; }
        if (vol & DARWIN_VOL_ENCODINGSUSED) { uint64_t v = UINT64_MAX; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_CAPABILITIES) {
            // Advertise persistent 64-bit object IDs, path-from-ID, symlinks, hardlinks, and
            // POSIX/Darwin attrlist interfaces so CoreFoundation/LaunchServices
            // (_kCFURLFileIDKey / FSNode checkResourceIsReachable) resolves ATTR_CMN_FILEID
            // instead of returning kLSAttributeNotFoundErr (-10813).
            const uint32_t base_fmt = 0x00000001u /* VOL_CAP_FMT_PERSISTENTOBJECTIDS */ |
                                      0x00000002u /* VOL_CAP_FMT_SYMBOLICLINKS */ |
                                      0x00000004u /* VOL_CAP_FMT_HARDLINKS */ |
                                      0x00000040u /* VOL_CAP_FMT_SPARSE_FILES */ |
                                      0x00000200u /* VOL_CAP_FMT_CASE_PRESERVING */ |
                                      0x00000400u /* VOL_CAP_FMT_FAST_STATFS */ |
                                      0x00000800u /* VOL_CAP_FMT_2TB_FILESIZE */ |
                                      0x00002000u /* VOL_CAP_FMT_HIDDEN_FILES */ |
                                      0x00004000u /* VOL_CAP_FMT_PATH_FROM_ID */ |
                                      0x00020000u /* VOL_CAP_FMT_64BIT_OBJECT_IDS */;
            const uint32_t base_int = DARWIN_VOL_CAP_INT_ATTRLIST |
                                      0x00000008u /* VOL_CAP_INT_READDIRATTR */ |
                                      0x00000100u /* VOL_CAP_INT_ADVLOCK */ |
                                      0x00000200u /* VOL_CAP_INT_FLOCK */ |
                                      0x00000800u /* VOL_CAP_INT_USERACCESS */ |
                                      0x00004000u /* VOL_CAP_INT_EXTENDED_ATTR */ |
                                      0x00040000u /* VOL_CAP_INT_RENAME_SWAP */ |
                                      0x00080000u /* VOL_CAP_INT_RENAME_EXCL */;
            const uint32_t caps[8] = {
                volume.volume_format | base_fmt, base_int, 0, 0,
                volume.volume_format_valid | base_fmt, base_int, 0, 0,
            };
            memcpy(out + pos, caps, sizeof(caps));
            pos += sizeof(caps);
        }
        if (vol & DARWIN_VOL_UUID) {
            uint64_t device = st->dev;
            uint8_t uuid[16] = {'V', 'M', 0, 0, 0, 0, 0x80, 0, 0x80, 'I', 'A', 0};
            if (!strcmp(mounted_on, "/")) {
                memcpy(uuid, darwin_device_media_uuid, sizeof(uuid));
            } else {
                for (unsigned i = 0; i < 4; ++i) {
                    uuid[2 + i] = (uint8_t)(device >> (8 * i));
                    uuid[12 + i] = (uint8_t)(device >> (32 + 8 * i));
                }
            }
            memcpy(out + pos, uuid, sizeof(uuid));
            pos += sizeof(uuid);
        }
        if (vol & DARWIN_VOL_MOUNTEXTFLAGS) { uint32_t v = 0; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_QUOTA_SIZE) { int64_t v = 0; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_RESERVED_SIZE) { int64_t v = 0; memcpy(out + pos, &v, 8); pos += 8; }
        if (vol & DARWIN_VOL_ATTRIBUTES) {
            const uint32_t attributes[10] = {
                DARWIN_CMN_SUPPORTED, DARWIN_VOL_SUPPORTED,
                DARWIN_DIR_SUPPORTED, DARWIN_FILE_SUPPORTED, 0,
                DARWIN_CMN_SUPPORTED, DARWIN_VOL_SUPPORTED,
                DARWIN_DIR_SUPPORTED, DARWIN_FILE_SUPPORTED, 0,
            };
            memcpy(out + pos, attributes, sizeof(attributes));
            pos += sizeof(attributes);
        }
        if (vol & DARWIN_VOL_FSTYPENAME) { fstype_ref_pos = pos; pos += 8; }
        if (vol & DARWIN_VOL_FSSUBTYPE) { uint32_t v = 0; memcpy(out + pos, &v, 4); pos += 4; }
        if (vol & DARWIN_VOL_OWNER) { uint32_t v = 0; memcpy(out + pos, &v, 4); pos += 4; }
    }

    // Fixed object-specific fields precede the payload of every attrreference_t.
    if (dir & DARWIN_DIR_LINKCOUNT) {
        uint32_t links = (uint32_t)st->nlink;
        memcpy(out + pos, &links, sizeof(links));
        pos += sizeof(links);
    }
    if (dir & DARWIN_DIR_MOUNTSTATUS) {
        const KernelMount *mount = files && fullpath && *fullpath ? kernel_files_find_mount(files, fullpath, NULL) : NULL;
        const char *on = darwin_volume_root(files, mount, fullpath, st->dev, volume_root);
        uint32_t status = mount && !strcmp(on, fullpath) ? 1u : 0u; // DIR_MNTSTATUS_MNTPOINT
        memcpy(out + pos, &status, sizeof(status));
        pos += sizeof(status);
    }
    if (dir & DARWIN_DIR_ALLOCSIZE) {
        int64_t v = (int64_t)st->blocks * 512;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (dir & DARWIN_DIR_IOBLOCKSIZE) {
        uint32_t v = st->blksize > 0 ? (uint32_t)st->blksize : 4096u;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (dir & DARWIN_DIR_DATALENGTH) {
        int64_t v = st->size;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_LINKCOUNT) {
        uint32_t links = (uint32_t)st->nlink;
        memcpy(out + pos, &links, sizeof(links));
        pos += sizeof(links);
    }
    if (file_attrs & DARWIN_FILE_TOTALSIZE) {
        int64_t v = st->size;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_ALLOCSIZE) {
        int64_t v = (int64_t)st->blocks * 512;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_IOBLOCKSIZE) {
        uint32_t v = st->blksize > 0 ? (uint32_t)st->blksize : 4096u;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_DEVTYPE) {
        uint32_t v = (uint32_t)st->rdev;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_DATALENGTH) {
        int64_t v = st->size;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_DATAALLOCSIZE) {
        int64_t v = (int64_t)st->blocks * 512;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_RSRCLENGTH) {
        int64_t v = 0;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (file_attrs & DARWIN_FILE_RSRCALLOCSIZE) {
        int64_t v = 0;
        memcpy(out + pos, &v, sizeof(v));
        pos += sizeof(v);
    }
    if (cmn & DARWIN_CMN_NAME) {
        const char *p = (fullpath && *fullpath) ? fullpath : "/";
        const char *slash = strrchr(p, '/');
        const char *base = (slash && slash[1]) ? slash + 1 : p;
        darwin_attrlist_pack_str(out, &pos, sizeof(out), name_ref_pos, base);
    }
    if (cmn & DARWIN_CMN_FULLPATH)
        darwin_attrlist_pack_str(out, &pos, sizeof(out), full_ref_pos, (fullpath && *fullpath) ? fullpath : "/");
    if (mnt_ref_pos) darwin_attrlist_pack_str(out, &pos, sizeof(out), mnt_ref_pos, mounted_on);
    if (vname_ref_pos) darwin_attrlist_pack_str(out, &pos, sizeof(out), vname_ref_pos, vol_name);
    if (mdev_ref_pos) darwin_attrlist_pack_str(out, &pos, sizeof(out), mdev_ref_pos, mounted_from);
    if (fstype_ref_pos) darwin_attrlist_pack_str(out, &pos, sizeof(out), fstype_ref_pos, fstype_name);

    if (pos > sizeof(out) - padding) return -LINUX_ERANGE;
    uint32_t total = (uint32_t)(pos + padding);
    size_t copied = capacity < total ? capacity : total;
    uint32_t reported = (options & REPORT_FULLSIZE) ? total : (uint32_t)copied;
    memcpy(out, &reported, sizeof(reported));
    return guest_copy_out(memory, buffer, out, copied);
}

// A volume selector such as ATTR_VOL_CAPABILITIES works without ATTR_VOL_INFO.
// Darwin accepts either volume or object-specific fields in one request.
static int darwin_select_attributes(DarwinAttrList *request, uint64_t options) {
    enum { PACK_INVAL_ATTRS = 8 };
    int partial = (request->common & DARWIN_CMN_RETURNED_ATTRS) != 0;
    if ((options & PACK_INVAL_ATTRS) && !partial) return -LINUX_EINVAL;
    if (request->volume && (request->directory || request->file)) return -LINUX_EINVAL;
    uint32_t common = DARWIN_CMN_SUPPORTED;
    if (request->volume) common |= DARWIN_CMN_SCRIPT | DARWIN_CMN_PAROBJID;
    if (!partial && ((!request->common && !request->volume && !request->directory && !request->file) ||
                     (request->common & ~common) ||
                     (request->volume & ~DARWIN_VOL_SUPPORTED) ||
                     (request->directory & ~DARWIN_DIR_SUPPORTED) ||
                     (request->file & ~DARWIN_FILE_SUPPORTED) || request->fork))
        return -LINUX_EOPNOTSUPP;
    request->common &= common;
    request->volume &= DARWIN_VOL_SUPPORTED;
    request->directory &= DARWIN_DIR_SUPPORTED;
    request->file &= DARWIN_FILE_SUPPORTED;
    return 0;
}

int darwin_getattrlist(KernelTask *task, const DarwinHost *darwin,
                              const GuestMemory *memory, const uint64_t args[8]) {
    enum {
        BITMAP_COUNT = 5,
        NOFOLLOW = 1,
        REPORT_FULLSIZE = 4,
        PACK_INVAL_ATTRS = 8,
        ATTR_CMN_EXTENDED = 0x20,
        RETURN_REALDEV = 0x200,
        NOFOLLOW_ANY = 0x800,
    };
    DarwinAttrList request;
    if (guest_copy_in(memory, args[1], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.count != BITMAP_COUNT || request.reserved) return -LINUX_EINVAL;
    int error = darwin_select_attributes(&request, args[4]);
    if (error) return error;
    const uint32_t cmn = request.common, vol = request.volume, dir = request.directory;
    if (args[4] & ~(uint64_t)(NOFOLLOW | REPORT_FULLSIZE | PACK_INVAL_ATTRS |
                              ATTR_CMN_EXTENDED | RETURN_REALDEV | NOFOLLOW_ANY))
        return -LINUX_EOPNOTSUPP;
    if (args[3] < sizeof(uint32_t)) return -LINUX_ERANGE;
    char pathname[KERNEL_PATH_MAX];
    error = guest_copy_string(memory, args[0], pathname, DARWIN_PATH_MAX);
    if (error) return error;
    KernelFiles *files = task->process->files;
    KernelStat st = {0};
    char fullpath[DARWIN_PATH_MAX] = {0};
    const KernelMount *mount = NULL;
    GuestFileDescription *file = NULL;
    if (vol) {
        error = kernel_files_open(files, pathname, KOPEN_PATH | (args[4] & NOFOLLOW ? KOPEN_NOFOLLOW : 0), &file);
        if (error) return error;
        error = kernel_file_stat(file, &st);
        if (!error) {
            int describe = kernel_files_describe_file_mount(files, guest_file_resource(file), fullpath, sizeof(fullpath), &mount);
            if (describe) {
                mount = darwin_file_mount(files, guest_file_resource(file));
                strcpy(fullpath, pathname);
            }
        }
    } else {
        unsigned stat_flags = (args[4] & NOFOLLOW) ? KERNEL_AT_SYMLINK_NOFOLLOW : 0;
        // Only volume attributes need an open resource. Keep the name
        // and the metadata from the same walk, including FSOPT_NOFOLLOW.
        int need_path = dir || (cmn & (DARWIN_CMN_FULLPATH | DARWIN_CMN_NAME));
        error = kernel_files_stat_named(files, KERNEL_AT_FDCWD, pathname, stat_flags, &st, &mount,
                                        need_path ? fullpath : NULL, sizeof(fullpath));
    }
    if (!error) {
        darwin_volume_identity(&st, mount);
        error = darwin_pack_attrlist(task, files, darwin, memory, file, pathname, &st, fullpath, mount,
                                     cmn, vol, dir, request.file, args[2], (size_t)args[3], args[4]);
    }
    if (file) guest_file_release(file);
    return error;
}

int64_t darwin_getattrlistbulk(KernelTask *task, const GuestMemory *memory, const uint64_t args[8]) {
    enum { BITMAP_COUNT = 5, PACK_INVAL_ATTRS = 8, ATTR_CMN_EXTENDED = 0x20 };
    const uint32_t fast_cmn = DARWIN_CMN_NAME | DARWIN_CMN_DEVID | DARWIN_CMN_FSID |
                              DARWIN_CMN_OBJTYPE | DARWIN_CMN_FILEID | DARWIN_CMN_RETURNED_ATTRS;
    const uint32_t stat_cmn = DARWIN_CMN_OBJTAG | DARWIN_CMN_OBJID | DARWIN_CMN_OBJPERMANENTID |
                              DARWIN_CMN_CRTIME | DARWIN_CMN_MODTIME | DARWIN_CMN_CHGTIME |
                              DARWIN_CMN_ACCTIME | DARWIN_CMN_OWNERID | DARWIN_CMN_GRPID |
                              DARWIN_CMN_ACCESSMASK | DARWIN_CMN_FLAGS | DARWIN_CMN_USERACCESS;
    const uint32_t supported_cmn = fast_cmn | stat_cmn;
    const uint32_t supported_dir = DARWIN_DIR_LINKCOUNT | DARWIN_DIR_MOUNTSTATUS |
                                   DARWIN_DIR_ALLOCSIZE | DARWIN_DIR_IOBLOCKSIZE | DARWIN_DIR_DATALENGTH;
    const uint32_t supported_file = DARWIN_FILE_LINKCOUNT | DARWIN_FILE_TOTALSIZE |
                                    DARWIN_FILE_ALLOCSIZE | DARWIN_FILE_IOBLOCKSIZE |
                                    DARWIN_FILE_DEVTYPE | DARWIN_FILE_DATALENGTH |
                                    DARWIN_FILE_DATAALLOCSIZE | DARWIN_FILE_RSRCLENGTH |
                                    DARWIN_FILE_RSRCALLOCSIZE;
    DarwinAttrList request;
    if (guest_copy_in(memory, args[1], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.count != BITMAP_COUNT || request.reserved || !(request.common & DARWIN_CMN_RETURNED_ATTRS))
        return -LINUX_EINVAL;
    if (request.volume) return -LINUX_EINVAL;
    int pack_inval = (args[4] & PACK_INVAL_ATTRS) != 0;
    int ext_cmn = (args[4] & ATTR_CMN_EXTENDED) != 0;
    if (!ext_cmn && request.fork) return -LINUX_EINVAL;
    if (pack_inval && ((request.common & ~(supported_cmn | DARWIN_CMN_ERROR)) ||
                       (request.directory & ~supported_dir) ||
                       (request.file & ~supported_file) ||
                       request.fork))
        return -LINUX_EOPNOTSUPP;
    size_t capacity = (size_t)args[3];
    if (!capacity || args[2] > UINT64_MAX - capacity) return -LINUX_EINVAL;
    int dirfd = (int)args[0];
    GuestFileDescription *file = guest_fd_acquire(task->process->files->table, dirfd);
    if (!file) return -LINUX_EBADF;
    const GuestFdResource *resource = guest_file_resource(file);
    int64_t result = -LINUX_ENOTDIR;
    if (resource->ops && resource->ops->getdents && resource->ops->lseek) {
        uint32_t cmn = request.common & supported_cmn;
        uint32_t dir_req = request.directory & supported_dir;
        uint32_t file_req = request.file & supported_file;
        int want_error = (request.common & DARWIN_CMN_ERROR) != 0;
        int need_stat = ((cmn & stat_cmn) || dir_req || file_req) != 0;
        // Even a mount point describes the directory entry on this volume.
        // Resolve the open directory once, before taking the position lock.
        uint8_t device[12];
        size_t device_size = 0;
        const KernelMount *dir_mount = NULL;
        uint32_t objtag_val = 26u; // VT_APFS
        if (cmn & (DARWIN_CMN_DEVID | DARWIN_CMN_FSID | DARWIN_CMN_OBJTAG)) {
            KernelStat st = {0};
            if (!kernel_overlayfs_directory_backing(resource, &st.dev, &st.ino) && kernel_file_stat(file, &st))
                cmn &= ~(DARWIN_CMN_DEVID | DARWIN_CMN_FSID);
            dir_mount = darwin_file_mount(task->process->files, resource);
            if (!dir_mount && (!st.dev || (cmn & (DARWIN_CMN_FSID | DARWIN_CMN_OBJTAG)))) {
                char path[DARWIN_PATH_MAX];
                if (kernel_files_describe_file_mount(task->process->files, resource, path, sizeof(path), &dir_mount))
                    cmn &= ~DARWIN_CMN_FSID;
            }
            darwin_volume_identity(&st, dir_mount);
            if (!st.dev) cmn &= ~(DARWIN_CMN_DEVID | DARWIN_CMN_FSID);
            device_size = darwin_pack_device(device, cmn, (uint32_t)st.dev, dir_mount);
            const char *on = dir_mount ? dir_mount->prefix : "/";
            objtag_val = darwin_mount_type(dir_mount, on) == 22u ? 26u : 0u;
        }
        guest_file_position_lock(file);
        int64_t last_off = resource->ops->lseek(resource->metadata, 0, 1);
        if (last_off < 0) {
            result = last_off;
        } else {
            uint8_t raw[8192];
            uint8_t out_buf[8192];
            size_t out_used = 0;
            size_t written = 0;
            int64_t count = 0;
            int err = 0;
            while (!err) {
                int64_t nread = kernel_overlayfs_volume_dirents(resource, raw, sizeof(raw));
                if (nread < 0) {
                    err = (int)nread;
                    break;
                }
                if (nread == 0) break;
                int full = 0;
                for (int64_t at = 0; at < nread;) {
                    uint64_t d_ino = 0;
                    int64_t d_off = 0;
                    uint16_t d_reclen = 0;
                    memcpy(&d_ino, raw + at, 8);
                    memcpy(&d_off, raw + at + 8, 8);
                    memcpy(&d_reclen, raw + at + 16, 2);
                    uint8_t d_type = raw[at + 18];
                    const char *name = (const char *)(raw + at + 19);
                    at += d_reclen;
                    if (!strcmp(name, ".") || !strcmp(name, "..")) {
                        last_off = d_off;
                        continue;
                    }
                    KernelStat st = {0};
                    int have_stat = 0;
                    int stat_err = 0;
                    if (need_stat) {
                        size_t namelen = strlen(name);
                        if (namelen < KERNEL_PATH_MAX) {
                            char child[KERNEL_PATH_MAX];
                            memcpy(child, name, namelen + 1);
                            stat_err = kernel_files_stat_named(task->process->files, dirfd, child,
                                                               KERNEL_AT_SYMLINK_NOFOLLOW, &st, NULL, NULL, 0);
                            if (!stat_err) have_stat = 1;
                        } else {
                            stat_err = -LINUX_ENAMETOOLONG;
                        }
                        if (!have_stat && !want_error) {
                            last_off = d_off;
                            continue;
                        }
                    }
                    int is_dir = have_stat ? ((st.mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR) : (d_type == 4);
                    uint32_t entry_cmn = have_stat || !need_stat
                                             ? cmn
                                             : ((cmn & (DARWIN_CMN_NAME | DARWIN_CMN_RETURNED_ATTRS)) | DARWIN_CMN_ERROR);
                    uint32_t entry_dir = (have_stat && is_dir) ? dir_req : 0;
                    uint32_t entry_file = (have_stat && !is_dir) ? file_req : 0;
                    uint32_t pack_cmn = pack_inval ? cmn : entry_cmn;
                    uint32_t pack_dir = pack_inval ? dir_req : entry_dir;
                    uint32_t pack_file = pack_inval ? file_req : entry_file;

                    uint8_t entry[768] = {0};
                    size_t pos = 4;
                    uint32_t ret_attrs[5] = {entry_cmn, 0, entry_dir, entry_file, 0};
                    memcpy(entry + pos, ret_attrs, sizeof(ret_attrs));
                    pos += sizeof(ret_attrs);
                    if ((entry_cmn & DARWIN_CMN_ERROR) || (pack_inval && want_error)) {
                        uint32_t ecode = stat_err ? (uint32_t)(-stat_err) : 0u;
                        memcpy(entry + pos, &ecode, sizeof(ecode));
                        pos += sizeof(ecode);
                    }
                    size_t name_ref_pos = 0;
                    if (pack_cmn & DARWIN_CMN_NAME) {
                        name_ref_pos = pos;
                        pos += 8;
                    }
                    if (pack_cmn & (DARWIN_CMN_DEVID | DARWIN_CMN_FSID)) {
                        memcpy(entry + pos, device, device_size);
                        pos += device_size;
                    }
                    if (pack_cmn & DARWIN_CMN_OBJTYPE) {
                        uint32_t objtype = 0;
                        if (have_stat) {
                            static const uint8_t vtypes[16] = {
                                [010] = 1, [004] = 2, [006] = 3, [002] = 4, [012] = 5, [014] = 6, [001] = 7,
                            };
                            objtype = vtypes[(st.mode >> 12) & 017];
                        } else {
                            switch (d_type) {
                            case 8: objtype = 1; break;  // DT_REG -> VREG
                            case 4: objtype = 2; break;  // DT_DIR -> VDIR
                            case 6: objtype = 3; break;  // DT_BLK -> VBLK
                            case 2: objtype = 4; break;  // DT_CHR -> VCHR
                            case 10: objtype = 5; break; // DT_LNK -> VLNK
                            case 12: objtype = 6; break; // DT_SOCK -> VSOCK
                            case 1: objtype = 7; break;  // DT_FIFO -> VFIFO
                            default: break;
                            }
                        }
                        memcpy(entry + pos, &objtype, sizeof(objtype));
                        pos += sizeof(objtype);
                    }
                    if (pack_cmn & DARWIN_CMN_OBJTAG) {
                        memcpy(entry + pos, &objtag_val, sizeof(objtag_val));
                        pos += sizeof(objtag_val);
                    }
                    uint64_t ino_val = have_stat ? st.ino : d_ino;
                    if (pack_cmn & DARWIN_CMN_OBJID) {
                        uint32_t objid[2] = {(uint32_t)ino_val, (uint32_t)(ino_val >> 32)};
                        memcpy(entry + pos, objid, sizeof(objid));
                        pos += sizeof(objid);
                    }
                    if (pack_cmn & DARWIN_CMN_OBJPERMANENTID) {
                        uint32_t objid[2] = {(uint32_t)ino_val, (uint32_t)(ino_val >> 32)};
                        memcpy(entry + pos, objid, sizeof(objid));
                        pos += sizeof(objid);
                    }
                    if (pack_cmn & DARWIN_CMN_CRTIME) {
                        DarwinTimespec ts = {st.btime.sec, st.btime.nsec};
                        memcpy(entry + pos, &ts, sizeof(ts));
                        pos += sizeof(ts);
                    }
                    if (pack_cmn & DARWIN_CMN_MODTIME) {
                        DarwinTimespec ts = {st.mtime.sec, st.mtime.nsec};
                        memcpy(entry + pos, &ts, sizeof(ts));
                        pos += sizeof(ts);
                    }
                    if (pack_cmn & DARWIN_CMN_CHGTIME) {
                        DarwinTimespec ts = {st.ctime.sec, st.ctime.nsec};
                        memcpy(entry + pos, &ts, sizeof(ts));
                        pos += sizeof(ts);
                    }
                    if (pack_cmn & DARWIN_CMN_ACCTIME) {
                        DarwinTimespec ts = {st.atime.sec, st.atime.nsec};
                        memcpy(entry + pos, &ts, sizeof(ts));
                        pos += sizeof(ts);
                    }
                    if (pack_cmn & DARWIN_CMN_OWNERID) {
                        uint32_t uid = st.uid;
                        memcpy(entry + pos, &uid, sizeof(uid));
                        pos += sizeof(uid);
                    }
                    if (pack_cmn & DARWIN_CMN_GRPID) {
                        uint32_t gid = st.gid;
                        memcpy(entry + pos, &gid, sizeof(gid));
                        pos += sizeof(gid);
                    }
                    if (pack_cmn & DARWIN_CMN_ACCESSMASK) {
                        uint32_t mode = st.mode;
                        memcpy(entry + pos, &mode, sizeof(mode));
                        pos += sizeof(mode);
                    }
                    if (pack_cmn & DARWIN_CMN_FLAGS) {
                        uint32_t flags = darwin_directory_flags(st.file_flags);
                        memcpy(entry + pos, &flags, sizeof(flags));
                        pos += sizeof(flags);
                    }
                    if (pack_cmn & DARWIN_CMN_USERACCESS) {
                        uint32_t ua = have_stat ? darwin_user_access(task, &st) : 0u;
                        memcpy(entry + pos, &ua, sizeof(ua));
                        pos += sizeof(ua);
                    }
                    if (pack_cmn & DARWIN_CMN_FILEID) {
                        memcpy(entry + pos, &ino_val, sizeof(ino_val));
                        pos += sizeof(ino_val);
                    }
                    if (pack_dir) {
                        if (pack_dir & DARWIN_DIR_LINKCOUNT) {
                            uint32_t v = is_dir ? (uint32_t)st.nlink : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_dir & DARWIN_DIR_MOUNTSTATUS) {
                            uint32_t v = 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_dir & DARWIN_DIR_ALLOCSIZE) {
                            int64_t v = is_dir ? (int64_t)st.blocks * 512 : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_dir & DARWIN_DIR_IOBLOCKSIZE) {
                            uint32_t v = is_dir ? (st.blksize > 0 ? (uint32_t)st.blksize : 4096u) : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_dir & DARWIN_DIR_DATALENGTH) {
                            int64_t v = is_dir ? st.size : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                    }
                    if (pack_file) {
                        if (pack_file & DARWIN_FILE_LINKCOUNT) {
                            uint32_t v = !is_dir ? (uint32_t)st.nlink : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_TOTALSIZE) {
                            int64_t v = !is_dir ? st.size : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_ALLOCSIZE) {
                            int64_t v = !is_dir ? (int64_t)st.blocks * 512 : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_IOBLOCKSIZE) {
                            uint32_t v = !is_dir ? (st.blksize > 0 ? (uint32_t)st.blksize : 4096u) : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_DEVTYPE) {
                            uint32_t v = !is_dir ? (uint32_t)st.rdev : 0u;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_DATALENGTH) {
                            int64_t v = !is_dir ? st.size : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_DATAALLOCSIZE) {
                            int64_t v = !is_dir ? (int64_t)st.blocks * 512 : 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_RSRCLENGTH) {
                            int64_t v = 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                        if (pack_file & DARWIN_FILE_RSRCALLOCSIZE) {
                            int64_t v = 0;
                            memcpy(entry + pos, &v, sizeof(v));
                            pos += sizeof(v);
                        }
                    }
                    if (pack_cmn & DARWIN_CMN_NAME) {
                        uint32_t nlen = (uint32_t)strlen(name) + 1;
                        if (pos + nlen + 8 > sizeof(entry)) {
                            last_off = d_off;
                            continue;
                        }
                        int32_t off = (int32_t)(pos - name_ref_pos);
                        memcpy(entry + name_ref_pos, &off, sizeof(off));
                        memcpy(entry + name_ref_pos + 4, &nlen, sizeof(nlen));
                        memcpy(entry + pos, name, nlen);
                        pos += (nlen + 3u) & ~3u;
                    }
                    pos = (pos + 7u) & ~7u;
                    if (written + pos > capacity) {
                        if (count == 0) err = -LINUX_ERANGE;
                        resource->ops->lseek(resource->metadata, last_off, 0);
                        full = 1;
                        break;
                    }
                    uint32_t elen = (uint32_t)pos;
                    memcpy(entry, &elen, sizeof(elen));
                    if (out_used + pos > sizeof(out_buf)) {
                        if (guest_copy_out(memory, args[2] + written - out_used, out_buf, out_used)) {
                            err = -LINUX_EFAULT;
                            break;
                        }
                        out_used = 0;
                    }
                    memcpy(out_buf + out_used, entry, pos);
                    out_used += pos;
                    written += pos;
                    ++count;
                    last_off = d_off;
                }
                if (full || count > 0) break;
            }
            if (!err && out_used > 0) {
                if (guest_copy_out(memory, args[2] + written - out_used, out_buf, out_used))
                    err = -LINUX_EFAULT;
            }
            result = err ? err : count;
        }
        guest_file_position_unlock(file);
    }
    guest_file_release(file);
    return result;
}

int darwin_fgetattrlist(KernelTask *task, const DarwinHost *darwin, const GuestMemory *memory,
                              const uint64_t args[8]) {
    enum { BITMAP_COUNT = 5, NOFOLLOW = 1, REPORT_FULLSIZE = 4, PACK_INVAL_ATTRS = 8,
           RETURN_REALDEV = 0x200, NOFOLLOW_ANY = 0x800 };
    DarwinAttrList request;
    if (guest_copy_in(memory, args[1], &request, sizeof(request))) return -LINUX_EFAULT;
    if (request.count != BITMAP_COUNT || request.reserved) return -LINUX_EINVAL;
    if (args[4] & ~(uint64_t)(NOFOLLOW | REPORT_FULLSIZE | PACK_INVAL_ATTRS |
                              DARWIN_FSOPT_ATTR_CMN_EXTENDED | RETURN_REALDEV | NOFOLLOW_ANY))
        return -LINUX_EOPNOTSUPP;
    if (args[3] < sizeof(uint32_t)) return -LINUX_ERANGE;
    GuestFileDescription *file = guest_fd_acquire((task->process->files ? task->process->files->table : NULL), (int)args[0]);
    if (!file) return -LINUX_EBADF;

    const int extended = !request.common && !request.volume && !request.directory && !request.file &&
                         request.fork == DARWIN_ATTR_CMNEXT_EXT_FLAGS &&
                         (args[4] & DARWIN_FSOPT_ATTR_CMN_EXTENDED);
    int error;
    if (extended) {
        DarwinFileVolume volume = {0};
        error = darwin && darwin->file_volume ? darwin->file_volume(guest_file_resource(file), &volume) : -LINUX_EOPNOTSUPP;
        if (error == -LINUX_EOPNOTSUPP) error = 0;
        if (!error) {
            uint32_t reply[3] = {0};
            const size_t copied = args[3] < sizeof(reply) ? (size_t)args[3] : sizeof(reply);
            reply[0] = (uint32_t)(args[4] & REPORT_FULLSIZE ? sizeof(reply) : copied);
            memcpy(reply + 1, &volume.extended_flags, sizeof(volume.extended_flags));
            error = guest_copy_out(memory, args[2], reply, copied);
        }
        guest_file_release(file);
        return error;
    }

    error = darwin_select_attributes(&request, args[4]);
    if (error) {
        guest_file_release(file);
        return error;
    }
    const uint32_t cmn = request.common, vol = request.volume, dir = request.directory;
    KernelStat st = {0};
    char fullpath[DARWIN_PATH_MAX] = {0};
    const KernelMount *mount = NULL;
    // Copy-up keeps an open directory's backing identity. Attribute
    // queries for mutable fields (permissions, times, flags) still stat it.
    const uint32_t identity = DARWIN_CMN_DEVID | DARWIN_CMN_FSID | DARWIN_CMN_OBJTYPE | DARWIN_CMN_OBJID |
                              DARWIN_CMN_OBJPERMANENTID | DARWIN_CMN_FILEID | DARWIN_CMN_NAME | DARWIN_CMN_FULLPATH |
                              DARWIN_CMN_RETURNED_ATTRS;
    uint64_t backing_dev, backing_ino;
    if (!(cmn & ~identity) && kernel_overlayfs_directory_backing(guest_file_resource(file), &backing_dev, &backing_ino)) {
        st = (KernelStat){.dev = backing_dev, .ino = backing_ino, .mode = KERNEL_S_IFDIR};
    } else {
        error = kernel_file_stat(file, &st);
    }
    // Generated files may only supply owns(), while tmpfs has describe_file().
    if (!error && (!st.dev || (cmn & DARWIN_CMN_FSID)))
        mount = darwin_file_mount(task->process->files, guest_file_resource(file));
    if (!error && (vol || dir || (cmn & (DARWIN_CMN_NAME | DARWIN_CMN_FULLPATH)) ||
                   (!mount && (cmn & DARWIN_CMN_FSID)))) {
        int describe = kernel_files_describe_file_mount(task->process->files, guest_file_resource(file),
                                                        fullpath, sizeof(fullpath), &mount);
        if (describe && dir && (st.mode & KERNEL_S_IFMT) == KERNEL_S_IFDIR) error = describe;
        else if (describe) {
            fullpath[0] = '/';
            fullpath[1] = '\0';
        }
    }
    if (!error) {
        darwin_volume_identity(&st, mount);
        error = darwin_pack_attrlist(task, task->process->files, darwin, memory, file, NULL, &st, fullpath, mount,
                                     cmn, vol, dir, request.file, args[2], (size_t)args[3], args[4]);
    }
    guest_file_release(file);
    return error;
}

int darwin_shm(KernelTask *task, const uint64_t args[8], int unlink) {
    enum { SHM_NAME_MAX = 31 };
    const GuestMemory *memory = task->process->memory;
    char name[SHM_NAME_MAX + 1];
    int error = guest_copy_string(memory, args[0], name, sizeof(name));
    if (error) return unlink && error == -LINUX_ENAMETOOLONG ? -LINUX_EINVAL : error;
    if (!*name) return -LINUX_EINVAL;
    KernelFiles *files = task->process->files;
    if (!files || !files->shm_objects) return -LINUX_ENOSYS;
    KernelTmpFs *shm = files->shm_objects;
    if (!shm->store) {
        error = kernel_tmpfs_attach(shm, task->process->instance, KERNEL_TMPFS_SHM_OBJECTS);
        if (error) return error;
        shm->track_regular_opens = 1;
    }
    if (unlink) return kernel_tmpfs_shm_unlink(shm, name);
    uint64_t flags;
    error = darwin_open_flags(args[1], &flags);
    if (error) return error;
    const uint64_t supported = KOPEN_ACCMODE | KOPEN_CREAT | KOPEN_EXCL | KOPEN_TRUNC |
                               KOPEN_CLOEXEC | KOPEN_NONBLOCK | KOPEN_APPEND;
    if ((flags & ~supported) || (flags & KOPEN_ACCMODE) == KOPEN_ACCMODE) return -LINUX_EINVAL;
    return kernel_tmpfs_shm_open(shm, files->table, name, flags, (uint32_t)args[2]);
}

