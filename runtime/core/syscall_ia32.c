// IA-32's system calls, as Linux's IA32_EMULATION answers them on an x86-64 CPU (refactor/57-ia32.md):
// the int $0x80 of a 32-bit process, with IA-32's numbers (arch/x86/entry/syscalls/syscall_32.tbl)
// and arguments in ebx, ecx, edx, esi, edi, ebp.
//
// Each number is the x86-64 call it is in Linux's table, and runs under that call's lock class
// (kernel_ia32_x86_number). Most are that call itself, with the arguments zero-extended (SAME),
// and those the call takes as signed ints sign-extended, as Linux's native handler truncates them;
// where Linux has a compat_sys_ handler, this file has a converter: it takes IA-32's structures
// in, gives the x86-64 call its own on the guest's stack below the stack pointer (where Linux's
// compat_alloc_user_space put them), and converts what the call wrote back to IA-32's layout.
// Nothing here knows a host: every call ends in core/syscall.c's x86-64 dispatch.

#include "syscall_ia32.h"

#include "abi_wire.h"
#include "guest.h"
#include "linux_errno.h"
#include "core/event/kernel_lock.h"
#include "core/event/park.h"
#include "core/task/signal.h"
#include "core/task/sys_signal.h"
#include "core/task/task.h"
#include "core/host.h"
#include "abi/guest_abi.h"

#include <stddef.h>
#include <string.h>

// ---- One call -----------------------------------------------------------------------------------

typedef struct {
    KernelTask *task;
    const GuestSyscall *call; // IA-32's
    const GuestMemory *memory;
    uint64_t a[6];            // its arguments, zero-extended
    uint64_t scratch;         // the lowest scratch byte taken so far (0: none yet)
} Ia32;

static GuestSyscallResult value(int64_t v) { return (GuestSyscallResult){.value = v}; }

// The call did not complete with a result to convert: an error, a park, an end.
static int failed(GuestSyscallResult r) { return r.exited || r.value < 0; }

static GuestSyscallResult x86(Ia32 *c, uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
    GuestSyscall call = {.number = number, .args = {a0, a1, a2, a3, a4, a5}, .regs = c->call->regs,
                         .seccomp_checked = c->call->seccomp_checked};
    return kernel_x86_64_dispatch(c->task, &call);
}

// `size` bytes of the guest's stack below its stack pointer, 16-byte aligned, for an x86-64
// structure the call reads or writes; 0 when the stack has no room (the call fails with EFAULT).
static uint64_t scratch(Ia32 *c, size_t size) {
    enum { MARGIN = 256, MOST = 64 << 10 };
    if (!c->scratch) {
        if (!c->call->regs || !c->task->process->abi) return 0;
        c->scratch = (c->task->process->abi->stack_pointer(c->call->regs) - MARGIN) & ~(uint64_t)15;
    }
    if (size > MOST || c->scratch < size + 4096) return 0;
    c->scratch = (c->scratch - size) & ~(uint64_t)15;
    return c->scratch;
}

static int in(Ia32 *c, uint64_t address, void *out, size_t size) {
    return guest_copy_in(c->memory, address, out, size) ? -LINUX_EFAULT : 0;
}

static int out(Ia32 *c, uint64_t address, const void *bytes, size_t size) {
    return guest_copy_out(c->memory, address, bytes, size) ? -LINUX_EFAULT : 0;
}

// A structure into scratch: its address, or 0 (EFAULT).
static uint64_t put(Ia32 *c, const void *bytes, size_t size) {
    uint64_t at = scratch(c, size);
    return at && !out(c, at, bytes, size) ? at : 0;
}

static uint64_t join(uint64_t low, uint64_t high) { return (uint32_t)low | (uint64_t)(uint32_t)high << 32; }
static uint64_t sx(uint64_t value) { return (uint64_t)(int64_t)(int32_t)value; }

// ---- Time --------------------------------------------------------------------------------------

typedef struct { int32_t sec, nsec; } Timespec32;
typedef struct { int32_t sec, usec; } Timeval32;
typedef struct { int64_t sec, nsec; } Timespec64;
typedef struct { int64_t sec, usec; } Timeval64;

// A struct timespec at IA-32 address `from` (0: none) as x86-64's in scratch (*to, 0 for none).
static int timespec_in(Ia32 *c, uint64_t from, uint64_t *to) {
    *to = 0;
    if (!from) return 0;
    Timespec32 t;
    if (in(c, from, &t, sizeof(t))) return -LINUX_EFAULT;
    Timespec64 wide = {t.sec, t.nsec};
    return (*to = put(c, &wide, sizeof(wide))) ? 0 : -LINUX_EFAULT;
}

static int timespec_out(Ia32 *c, uint64_t wide_at, uint64_t to) {
    Timespec64 wide;
    if (in(c, wide_at, &wide, sizeof(wide))) return -LINUX_EFAULT;
    Timespec32 t = {(int32_t)wide.sec, (int32_t)wide.nsec};
    return out(c, to, &t, sizeof(t));
}

static int timeval_in(Ia32 *c, uint64_t from, uint64_t *to, size_t count) {
    *to = 0;
    if (!from) return 0;
    Timeval64 wide[2];
    for (size_t i = 0; i < count; ++i) {
        Timeval32 t;
        if (in(c, from + i * sizeof(t), &t, sizeof(t))) return -LINUX_EFAULT;
        wide[i] = (Timeval64){t.sec, t.usec};
    }
    return (*to = put(c, wide, count * sizeof(wide[0]))) ? 0 : -LINUX_EFAULT;
}

static int timeval_out(Ia32 *c, uint64_t wide_at, uint64_t to, size_t count) {
    for (size_t i = 0; i < count; ++i) {
        Timeval64 wide;
        if (in(c, wide_at + i * sizeof(wide), &wide, sizeof(wide))) return -LINUX_EFAULT;
        Timeval32 t = {(int32_t)wide.sec, (int32_t)wide.usec};
        if (out(c, to + i * sizeof(t), &t, sizeof(t))) return -LINUX_EFAULT;
    }
    return 0;
}

// A call whose argument `slot` is a struct timespec, in (`dir` & 1) and out (`dir` & 2).
static GuestSyscallResult with_timespec(Ia32 *c, uint64_t number, int slot, int dir, size_t count) {
    uint64_t args[6];
    memcpy(args, c->a, sizeof(args));
    uint64_t user = c->a[slot];
    if (user) {
        uint64_t wide = scratch(c, count * sizeof(Timespec64));
        if (!wide) return value(-LINUX_EFAULT);
        for (size_t i = 0; (dir & 1) && i < count; ++i) {
            Timespec32 t;
            if (in(c, user + i * sizeof(t), &t, sizeof(t))) return value(-LINUX_EFAULT);
            Timespec64 w = {t.sec, t.nsec};
            if (out(c, wide + i * sizeof(w), &w, sizeof(w))) return value(-LINUX_EFAULT);
        }
        args[slot] = wide;
    }
    GuestSyscallResult r = x86(c, number, args[0], args[1], args[2], args[3], args[4], args[5]);
    // clock_nanosleep and nanosleep write what remains when interrupted.
    int wrote = !failed(r) || r.value == -LINUX_EINTR;
    for (size_t i = 0; user && (dir & 2) && wrote && i < count; ++i)
        if (timespec_out(c, args[slot] + i * sizeof(Timespec64), user + i * sizeof(Timespec32))) return value(-LINUX_EFAULT);
    return r;
}

// itimerspec (timer_settime, timerfd_settime: new in `in_slot`, old out in `out_slot`; gettime: out).
static GuestSyscallResult with_itimerspec(Ia32 *c, uint64_t number, int in_slot, int out_slot) {
    uint64_t args[6];
    memcpy(args, c->a, sizeof(args));
    if (in_slot >= 0 && c->a[in_slot]) {
        Timespec32 t[2];
        if (in(c, c->a[in_slot], t, sizeof(t))) return value(-LINUX_EFAULT);
        Timespec64 w[2] = {{t[0].sec, t[0].nsec}, {t[1].sec, t[1].nsec}};
        if (!(args[in_slot] = put(c, w, sizeof(w)))) return value(-LINUX_EFAULT);
    }
    if (out_slot >= 0 && c->a[out_slot] && !(args[out_slot] = scratch(c, 2 * sizeof(Timespec64))))
        return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, number, args[0], args[1], args[2], args[3], args[4], args[5]);
    if (!failed(r) && out_slot >= 0 && c->a[out_slot])
        for (int i = 0; i < 2; ++i)
            if (timespec_out(c, args[out_slot] + i * sizeof(Timespec64), c->a[out_slot] + i * sizeof(Timespec32)))
                return value(-LINUX_EFAULT);
    return r;
}

// itimerval (setitimer, getitimer).
static GuestSyscallResult with_itimerval(Ia32 *c, uint64_t number, int in_slot, int out_slot) {
    uint64_t args[6];
    memcpy(args, c->a, sizeof(args));
    if (in_slot >= 0 && c->a[in_slot] && timeval_in(c, c->a[in_slot], &args[in_slot], 2)) return value(-LINUX_EFAULT);
    if (c->a[out_slot] && !(args[out_slot] = scratch(c, 2 * sizeof(Timeval64)))) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, number, args[0], args[1], args[2], args[3], args[4], args[5]);
    if (!failed(r) && c->a[out_slot] && timeval_out(c, args[out_slot], c->a[out_slot], 2)) return value(-LINUX_EFAULT);
    return r;
}

// ---- Files --------------------------------------------------------------------------------------

typedef struct __attribute__((packed)) {
    uint64_t dev;
    uint32_t pad0, ino32, mode, nlink, uid, gid;
    uint64_t rdev;
    uint32_t pad3;
    int64_t size;
    uint32_t blksize;
    uint64_t blocks;
    uint32_t atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec;
    uint64_t ino;
} Stat64;
_Static_assert(sizeof(Stat64) == 96, "IA-32 struct stat64");

typedef struct {
    uint32_t dev, ino;
    uint16_t mode, nlink, uid, gid;
    uint32_t rdev, size, blksize, blocks, atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec, unused[2];
} Stat32;
_Static_assert(sizeof(Stat32) == 64, "IA-32 struct stat");

// A stat call x86-64's way into scratch (`slot` its buffer), then IA-32's stat64 or (old) stat.
static GuestSyscallResult with_stat(Ia32 *c, uint64_t number, const uint64_t args_in[6], int slot, int old) {
    uint64_t args[6];
    memcpy(args, args_in, sizeof(args));
    uint64_t user = args[slot];
    if (!(args[slot] = scratch(c, sizeof(LinuxStatX86_64)))) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, number, args[0], args[1], args[2], args[3], args[4], args[5]);
    if (failed(r)) return r;
    LinuxStatX86_64 s;
    if (in(c, args[slot], &s, sizeof(s))) return value(-LINUX_EFAULT);
    if (!old) {
        Stat64 t = {.dev = s.st_dev, .ino32 = (uint32_t)s.st_ino, .mode = s.st_mode, .nlink = (uint32_t)s.st_nlink,
                    .uid = s.st_uid, .gid = s.st_gid, .rdev = s.st_rdev, .size = s.st_size,
                    .blksize = (uint32_t)s.st_blksize, .blocks = (uint64_t)s.st_blocks,
                    .atime = (uint32_t)s.st_atime_sec, .atime_nsec = (uint32_t)s.st_atime_nsec,
                    .mtime = (uint32_t)s.st_mtime_sec, .mtime_nsec = (uint32_t)s.st_mtime_nsec,
                    .ctime = (uint32_t)s.st_ctime_sec, .ctime_nsec = (uint32_t)s.st_ctime_nsec, .ino = s.st_ino};
        return out(c, user, &t, sizeof(t)) ? value(-LINUX_EFAULT) : r;
    }
    // Linux's cp_compat_stat: old device numbers (8-bit major and minor) and 32-bit fields.
    uint64_t major = (s.st_dev >> 8) & 0xfff, minor = (s.st_dev & 0xff) | ((s.st_dev >> 12) & 0xfff00);
    uint64_t rmajor = (s.st_rdev >> 8) & 0xfff, rminor = (s.st_rdev & 0xff) | ((s.st_rdev >> 12) & 0xfff00);
    if (major > 255 || minor > 255 || rmajor > 255 || rminor > 255 || s.st_ino >> 32 || s.st_size >> 31 ||
        s.st_nlink > 0xffff)
        return value(-LINUX_EOVERFLOW);
    Stat32 t = {.dev = (uint32_t)(major << 8 | minor), .ino = (uint32_t)s.st_ino, .mode = (uint16_t)s.st_mode,
                .nlink = (uint16_t)s.st_nlink, .uid = s.st_uid > 0xffff ? 65534 : (uint16_t)s.st_uid,
                .gid = s.st_gid > 0xffff ? 65534 : (uint16_t)s.st_gid, .rdev = (uint32_t)(rmajor << 8 | rminor),
                .size = (uint32_t)s.st_size, .blksize = (uint32_t)s.st_blksize, .blocks = (uint32_t)s.st_blocks,
                .atime = (uint32_t)s.st_atime_sec, .atime_nsec = (uint32_t)s.st_atime_nsec,
                .mtime = (uint32_t)s.st_mtime_sec, .mtime_nsec = (uint32_t)s.st_mtime_nsec,
                .ctime = (uint32_t)s.st_ctime_sec, .ctime_nsec = (uint32_t)s.st_ctime_nsec};
    return out(c, user, &t, sizeof(t)) ? value(-LINUX_EFAULT) : r;
}

typedef struct __attribute__((packed)) {
    uint32_t type, bsize;
    uint64_t blocks, bfree, bavail, files, ffree;
    int32_t fsid[2];
    uint32_t namelen, frsize, flags, spare[4];
} Statfs64;
_Static_assert(sizeof(Statfs64) == 84, "IA-32 struct statfs64");

typedef struct {
    uint32_t type, bsize, blocks, bfree, bavail, files, ffree;
    int32_t fsid[2];
    uint32_t namelen, frsize, flags, spare[4];
} Statfs32;
_Static_assert(sizeof(Statfs32) == 64, "IA-32 struct statfs");

// statfs, fstatfs (`old`: IA-32's struct statfs) and statfs64, fstatfs64 (whose size argument must
// be the structure's).
static GuestSyscallResult with_statfs(Ia32 *c, uint64_t number, int old) {
    uint64_t user = old ? c->a[1] : c->a[2];
    if (!old && c->a[1] != sizeof(Statfs64)) return value(-LINUX_EINVAL);
    uint64_t wide = scratch(c, sizeof(LinuxStatfs));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, number, c->a[0], wide, 0, 0, 0, 0);
    if (failed(r)) return r;
    LinuxStatfs s;
    if (in(c, wide, &s, sizeof(s))) return value(-LINUX_EFAULT);
    if (!old) {
        Statfs64 t = {.type = (uint32_t)s.f_type, .bsize = (uint32_t)s.f_bsize, .blocks = s.f_blocks, .bfree = s.f_bfree,
                      .bavail = s.f_bavail, .files = s.f_files, .ffree = s.f_ffree, .fsid = {s.f_fsid[0], s.f_fsid[1]},
                      .namelen = (uint32_t)s.f_namelen, .frsize = (uint32_t)s.f_frsize, .flags = (uint32_t)s.f_flags};
        return out(c, user, &t, sizeof(t)) ? value(-LINUX_EFAULT) : r;
    }
    // Linux's put_compat_statfs: counts that do not fit are EOVERFLOW (files and ffree of ~0 are -1).
    if ((s.f_blocks | s.f_bfree | s.f_bavail | (uint64_t)s.f_bsize | (uint64_t)s.f_frsize) >> 32 ||
        (s.f_files != UINT64_MAX && s.f_files >> 32) || (s.f_ffree != UINT64_MAX && s.f_ffree >> 32))
        return value(-LINUX_EOVERFLOW);
    Statfs32 t = {.type = (uint32_t)s.f_type, .bsize = (uint32_t)s.f_bsize, .blocks = (uint32_t)s.f_blocks,
                  .bfree = (uint32_t)s.f_bfree, .bavail = (uint32_t)s.f_bavail, .files = (uint32_t)s.f_files,
                  .ffree = (uint32_t)s.f_ffree, .fsid = {s.f_fsid[0], s.f_fsid[1]}, .namelen = (uint32_t)s.f_namelen,
                  .frsize = (uint32_t)s.f_frsize, .flags = (uint32_t)s.f_flags};
    return out(c, user, &t, sizeof(t)) ? value(-LINUX_EFAULT) : r;
}

typedef struct { uint32_t base, len; } Iovec32;
typedef struct { uint64_t base, len; } Iovec64;
enum { IOV_MAX = 1024 };

// IA-32's iovec array at `from` as x86-64's in scratch.
static int iovec_in(Ia32 *c, uint64_t from, uint64_t count, uint64_t *to) {
    *to = 0;
    if (count > IOV_MAX) return -LINUX_EINVAL;
    if (!count) return 0;
    uint64_t at = scratch(c, count * sizeof(Iovec64));
    if (!at) return -LINUX_EFAULT;
    for (uint64_t i = 0; i < count; ++i) {
        Iovec32 v;
        if (in(c, from + i * sizeof(v), &v, sizeof(v))) return -LINUX_EFAULT;
        Iovec64 w = {v.base, v.len};
        if (out(c, at + i * sizeof(w), &w, sizeof(w))) return -LINUX_EFAULT;
    }
    *to = at;
    return 0;
}

// A call whose argument `slot` is an iovec array of `count_slot` elements.
static GuestSyscallResult with_iovec(Ia32 *c, uint64_t number, int slot, int count_slot, const uint64_t in_args[6]) {
    uint64_t args[6];
    memcpy(args, in_args, sizeof(args));
    int error = iovec_in(c, c->a[slot], c->a[count_slot], &args[slot]);
    if (error) return value(error);
    return x86(c, number, args[0], args[1], args[2], args[3], args[4], args[5]);
}

// fcntl's locks: struct flock (32-bit offsets) and IA-32's packed struct flock64, as x86-64's.
typedef struct { int16_t type, whence; int32_t start, len, pid; } Flock32;
typedef struct __attribute__((packed)) { int16_t type, whence; int64_t start, len; int32_t pid; } Flock64Packed;
typedef struct { int16_t type, whence; int64_t start, len; int32_t pid; } Flock64;
_Static_assert(sizeof(Flock32) == 16 && sizeof(Flock64Packed) == 24 && sizeof(Flock64) == 32, "struct flock");

static GuestSyscallResult fcntl_ia32(Ia32 *c, int fcntl64) {
    enum { F_GETLK = 5, F_SETLK = 6, F_SETLKW = 7, F_GETLK64 = 12, F_SETLK64 = 13, F_SETLKW64 = 14,
           F_OFD_GETLK = 36, F_OFD_SETLK = 37, F_OFD_SETLKW = 38 };
    uint32_t cmd = (uint32_t)c->a[1];
    int packed64 = (fcntl64 && cmd >= F_GETLK64 && cmd <= F_SETLKW64) || (cmd >= F_OFD_GETLK && cmd <= F_OFD_SETLKW);
    int narrow = cmd >= F_GETLK && cmd <= F_SETLKW;
    if (!packed64 && !narrow) {
        if (!fcntl64 && cmd >= F_GETLK64 && cmd <= F_SETLKW64) return value(-LINUX_EINVAL);
        return x86(c, 72, sx(c->a[0]), cmd, c->a[2], 0, 0, 0);
    }
    uint32_t wide_cmd = cmd >= F_GETLK64 && cmd <= F_SETLKW64 ? cmd - F_GETLK64 + F_GETLK : cmd;
    Flock64 lock;
    if (packed64) {
        Flock64Packed p;
        if (in(c, c->a[2], &p, sizeof(p))) return value(-LINUX_EFAULT);
        lock = (Flock64){p.type, p.whence, p.start, p.len, p.pid};
    } else {
        Flock32 n;
        if (in(c, c->a[2], &n, sizeof(n))) return value(-LINUX_EFAULT);
        lock = (Flock64){n.type, n.whence, n.start, n.len, n.pid};
    }
    uint64_t wide = put(c, &lock, sizeof(lock));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 72, sx(c->a[0]), wide_cmd, wide, 0, 0, 0);
    if (failed(r) || (wide_cmd != F_GETLK && wide_cmd != F_OFD_GETLK)) return r;
    if (in(c, wide, &lock, sizeof(lock))) return value(-LINUX_EFAULT);
    if (packed64) {
        Flock64Packed p = {lock.type, lock.whence, lock.start, lock.len, lock.pid};
        return out(c, c->a[2], &p, sizeof(p)) ? value(-LINUX_EFAULT) : r;
    }
    if (lock.start != (int32_t)lock.start || lock.len != (int32_t)lock.len) return value(-LINUX_EOVERFLOW);
    Flock32 n = {lock.type, lock.whence, (int32_t)lock.start, (int32_t)lock.len, lock.pid};
    return out(c, c->a[2], &n, sizeof(n)) ? value(-LINUX_EFAULT) : r;
}

// getdents (141): getdents64's records into the caller's buffer, then rewritten in place as IA-32's
// struct linux_dirent (each smaller than the record it comes from).
static GuestSyscallResult getdents_ia32(Ia32 *c) {
    uint64_t buffer = c->a[1], size = c->a[2];
    GuestSyscallResult r = x86(c, 217, sx(c->a[0]), buffer, size, 0, 0, 0);
    if (failed(r) || !r.value) return r;
    unsigned char bytes[32768];
    uint64_t total = (uint64_t)r.value, done = 0, written = 0;
    while (done < total) {
        uint64_t piece = total - done < sizeof(bytes) ? total - done : sizeof(bytes);
        if (in(c, buffer + done, bytes, piece)) return value(-LINUX_EFAULT);
        size_t at = 0;
        while (at + 19 <= piece) {
            uint64_t ino, off;
            uint16_t reclen;
            memcpy(&ino, bytes + at, 8);
            memcpy(&off, bytes + at + 8, 8);
            memcpy(&reclen, bytes + at + 16, 2);
            if (!reclen || at + reclen > piece) break;
            unsigned char type = bytes[at + 18];
            const char *name = (const char *)bytes + at + 19;
            size_t length = strnlen(name, reclen - 19);
            // Linux's compat_filldir: an inode number that does not fit is EOVERFLOW; the offset,
            // a cookie the next call is given back, is cut to 32 bits.
            if (ino >> 32) return value(-LINUX_EOVERFLOW);
            uint16_t narrow = (uint16_t)((10 + length + 2 + 3) & ~(size_t)3);
            unsigned char record[300] = {0};
            uint32_t ino32 = (uint32_t)ino, off32 = (uint32_t)off;
            memcpy(record, &ino32, 4);
            memcpy(record + 4, &off32, 4);
            memcpy(record + 8, &narrow, 2);
            memcpy(record + 10, name, length);
            record[narrow - 1] = type;
            if (out(c, buffer + written, record, narrow)) return value(-LINUX_EFAULT);
            written += narrow;
            at += reclen;
        }
        if (!at) break;
        done += at;
    }
    return value((int64_t)written);
}

// select's fd_sets: IA-32's are arrays of 32-bit words, ceil(n/32) of them; x86-64's of 64-bit
// words. The bits are the same, little-endian; the sizes differ.
static int fdset_in(Ia32 *c, uint64_t from, uint64_t n, uint64_t *to) {
    *to = 0;
    if (!from) return 0;
    size_t narrow = ((n + 31) / 32) * 4, wide = ((n + 63) / 64) * 8;
    unsigned char bytes[1024 / 8 * 16] = {0};
    if (wide > sizeof(bytes)) return -LINUX_EINVAL;
    if (narrow && in(c, from, bytes, narrow)) return -LINUX_EFAULT;
    return (*to = put(c, bytes, wide ? wide : 8)) ? 0 : -LINUX_EFAULT;
}

static int fdset_out(Ia32 *c, uint64_t wide_at, uint64_t to, uint64_t n) {
    if (!to) return 0;
    size_t narrow = ((n + 31) / 32) * 4;
    unsigned char bytes[1024 / 8 * 16];
    if (narrow > sizeof(bytes)) return -LINUX_EINVAL;
    if (narrow && (in(c, wide_at, bytes, narrow) || out(c, to, bytes, narrow))) return -LINUX_EFAULT;
    return 0;
}

// select (`timeval`: _newselect's struct timeval, or pselect6's timespec; `time64` pselect6_time64)
// and pselect6's sigset argument {const sigset_t *, size_t}.
static GuestSyscallResult select_ia32(Ia32 *c, int pselect, int time64) {
    uint64_t n = (uint32_t)c->a[0];
    if ((int32_t)c->a[0] < 0) return value(-LINUX_EINVAL);
    uint64_t sets[3];
    for (int i = 0; i < 3; ++i) {
        int error = fdset_in(c, c->a[1 + i], n, &sets[i]);
        if (error) return value(error);
    }
    uint64_t timeout = 0;
    if (c->a[4]) {
        int error = !pselect ? timeval_in(c, c->a[4], &timeout, 1)
                    : time64  ? ((timeout = c->a[4]), 0)
                              : timespec_in(c, c->a[4], &timeout);
        if (error) return value(error);
    }
    uint64_t sigset = 0;
    if (pselect && c->a[5]) {
        uint32_t pair[2];
        if (in(c, c->a[5], pair, sizeof(pair))) return value(-LINUX_EFAULT);
        uint64_t wide[2] = {pair[0], pair[1]};
        if (!(sigset = put(c, wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = pselect ? x86(c, 270, n, sets[0], sets[1], sets[2], timeout, sigset)
                                   : x86(c, 23, n, sets[0], sets[1], sets[2], timeout, 0);
    if (r.exited || (r.value < 0 && r.value != -LINUX_EINTR)) return r;
    for (int i = 0; i < 3 && r.value >= 0; ++i)
        if (sets[i] && fdset_out(c, sets[i], c->a[1 + i], n)) return value(-LINUX_EFAULT);
    // Linux writes the time left back, for select and pselect6 alike.
    if (timeout && !time64) {
        int error = pselect ? timespec_out(c, timeout, c->a[4]) : timeval_out(c, timeout, c->a[4], 1);
        if (error) return value(error);
    }
    return r;
}

// ---- Signals ------------------------------------------------------------------------------------

typedef struct { uint32_t handler, flags, restorer, mask[2]; } SigAction32;
typedef struct { uint32_t handler, mask, flags, restorer; } OldSigAction32;
typedef struct { uint32_t sp; int32_t flags; uint32_t size; } Stack32;

static GuestSyscallResult sigaction_ia32(Ia32 *c, int old) {
    uint64_t act = 0, oact = 0;
    if (c->a[1]) {
        LinuxSigAction wide;
        if (old) {
            OldSigAction32 a;
            if (in(c, c->a[1], &a, sizeof(a))) return value(-LINUX_EFAULT);
            wide = (LinuxSigAction){a.handler, a.flags, a.restorer, a.mask};
        } else {
            SigAction32 a;
            if (in(c, c->a[1], &a, sizeof(a))) return value(-LINUX_EFAULT);
            wide = (LinuxSigAction){a.handler, a.flags, a.restorer, a.mask[0] | (uint64_t)a.mask[1] << 32};
        }
        if (!(act = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    if (c->a[2] && !(oact = scratch(c, sizeof(LinuxSigAction)))) return value(-LINUX_EFAULT);
    if (!old && c->a[3] != 8) return value(-LINUX_EINVAL);
    GuestSyscallResult r = x86(c, 13, sx(c->a[0]), act, oact, 8, 0, 0);
    if (failed(r) || !oact) return r;
    LinuxSigAction wide;
    if (in(c, oact, &wide, sizeof(wide))) return value(-LINUX_EFAULT);
    int error;
    if (old) {
        OldSigAction32 a = {(uint32_t)wide.handler, (uint32_t)wide.mask, (uint32_t)wide.flags, (uint32_t)wide.restorer};
        error = out(c, c->a[2], &a, sizeof(a));
    } else {
        SigAction32 a = {(uint32_t)wide.handler, (uint32_t)wide.flags, (uint32_t)wide.restorer,
                         {(uint32_t)wide.mask, (uint32_t)(wide.mask >> 32)}};
        error = out(c, c->a[2], &a, sizeof(a));
    }
    return error ? value(error) : r;
}

// sigprocmask (126) on the old 32-bit masks: the low word changes, the high one stays.
static GuestSyscallResult sigprocmask_old(Ia32 *c) {
    uint64_t set = 0, old = c->a[2] ? scratch(c, 8) : 0;
    if (c->a[2] && !old) return value(-LINUX_EFAULT);
    if (c->a[1]) {
        uint32_t narrow;
        if (in(c, c->a[1], &narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
        uint64_t wide = narrow;
        if (!(set = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    // SIG_SETMASK of the low word keeps the high one: as Linux's sys_sigprocmask, block and
    // unblock work on the word alone, and set replaces only it.
    uint32_t how = (uint32_t)c->a[0];
    if (how == 2 && set) {
        uint64_t current = scratch(c, 8);
        if (!current) return value(-LINUX_EFAULT);
        GuestSyscallResult r = x86(c, 14, 0, 0, current, 8, 0, 0);
        if (failed(r)) return r;
        uint64_t mask, wide;
        if (in(c, current, &mask, 8) || in(c, set, &wide, 8)) return value(-LINUX_EFAULT);
        wide |= mask & ~(uint64_t)0xffffffffu;
        if (out(c, set, &wide, 8)) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = x86(c, 14, how, set, old, 8, 0, 0);
    if (failed(r) || !old) return r;
    uint64_t wide;
    if (in(c, old, &wide, 8)) return value(-LINUX_EFAULT);
    uint32_t narrow = (uint32_t)wide;
    return out(c, c->a[2], &narrow, sizeof(narrow)) ? value(-LINUX_EFAULT) : r;
}

static GuestSyscallResult sigaltstack_ia32(Ia32 *c) {
    uint64_t ss = 0, old = c->a[1] ? scratch(c, sizeof(LinuxStackT)) : 0;
    if (c->a[1] && !old) return value(-LINUX_EFAULT);
    if (c->a[0]) {
        Stack32 s;
        if (in(c, c->a[0], &s, sizeof(s))) return value(-LINUX_EFAULT);
        LinuxStackT wide = {.ss_sp = s.sp, .ss_flags = s.flags, .ss_size = s.size};
        if (!(ss = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = x86(c, 131, ss, old, 0, 0, 0, 0);
    if (failed(r) || !old) return r;
    LinuxStackT wide;
    if (in(c, old, &wide, sizeof(wide))) return value(-LINUX_EFAULT);
    Stack32 s = {(uint32_t)wide.ss_sp, wide.ss_flags, (uint32_t)wide.ss_size};
    return out(c, c->a[1], &s, sizeof(s)) ? value(-LINUX_EFAULT) : r;
}

// A siginfo_t argument in (rt_sigqueueinfo and its kin: `slot`).
static GuestSyscallResult with_siginfo_in(Ia32 *c, uint64_t number, int slot) {
    uint64_t args[6];
    memcpy(args, c->a, sizeof(args));
    for (int i = 0; i < slot; ++i) args[i] = sx(args[i]);
    if (c->a[slot]) {
        LinuxSigInfo32 narrow;
        LinuxSigInfo wide;
        if (in(c, c->a[slot], &narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
        kernel_siginfo_from_ia32(&narrow, &wide, 0);
        if (!(args[slot] = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    return x86(c, number, args[0], args[1], args[2], args[3], args[4], args[5]);
}

static int siginfo_out(Ia32 *c, uint64_t wide_at, uint64_t to, int child_event) {
    LinuxSigInfo wide;
    LinuxSigInfo32 narrow;
    if (in(c, wide_at, &wide, sizeof(wide))) return -LINUX_EFAULT;
    kernel_siginfo_to_ia32(&wide, &narrow, child_event);
    return out(c, to, &narrow, sizeof(narrow));
}

static GuestSyscallResult sigtimedwait_ia32(Ia32 *c, int time64) {
    uint64_t info = c->a[1] ? scratch(c, sizeof(LinuxSigInfo)) : 0, timeout = c->a[2];
    if (c->a[1] && !info) return value(-LINUX_EFAULT);
    if (timeout && !time64 && timespec_in(c, c->a[2], &timeout)) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 128, c->a[0], info, timeout, c->a[3], 0, 0);
    if (failed(r) || !info) return r;
    return siginfo_out(c, info, c->a[1], 0) ? value(-LINUX_EFAULT) : r;
}

// ---- Processes ----------------------------------------------------------------------------------

typedef struct {
    Timeval32 utime, stime;
    int32_t rest[14];
} Rusage32;
typedef struct {
    Timeval64 utime, stime;
    int64_t rest[14];
} Rusage64;

static int rusage_out(Ia32 *c, uint64_t wide_at, uint64_t to) {
    Rusage64 w;
    if (in(c, wide_at, &w, sizeof(w))) return -LINUX_EFAULT;
    Rusage32 n = {{(int32_t)w.utime.sec, (int32_t)w.utime.usec}, {(int32_t)w.stime.sec, (int32_t)w.stime.usec}, {0}};
    for (int i = 0; i < 14; ++i) n.rest[i] = (int32_t)w.rest[i];
    return out(c, to, &n, sizeof(n));
}

static GuestSyscallResult wait4_ia32(Ia32 *c, uint64_t pid, uint64_t status, uint64_t options, uint64_t usage) {
    uint64_t wide = usage ? scratch(c, sizeof(Rusage64)) : 0;
    if (usage && !wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 61, sx(pid), status, options, wide, 0, 0);
    if (failed(r) || !usage || !r.value) return r;
    return rusage_out(c, wide, usage) ? value(-LINUX_EFAULT) : r;
}

static GuestSyscallResult waitid_ia32(Ia32 *c) {
    uint64_t info = c->a[2] ? scratch(c, sizeof(LinuxSigInfo)) : 0, usage = c->a[4] ? scratch(c, sizeof(Rusage64)) : 0;
    if ((c->a[2] && !info) || (c->a[4] && !usage)) return value(-LINUX_EFAULT);
    if (info) {
        LinuxSigInfo zero = {0}; // a WNOHANG with nothing to report leaves si_pid 0
        if (out(c, info, &zero, sizeof(zero))) return value(-LINUX_EFAULT);
    }
    GuestSyscallResult r = x86(c, 247, c->a[0], sx(c->a[1]), info, c->a[3], usage, 0);
    if (failed(r)) return r;
    if (info && siginfo_out(c, info, c->a[2], 1)) return value(-LINUX_EFAULT);
    if (usage && rusage_out(c, usage, c->a[4])) return value(-LINUX_EFAULT);
    return r;
}

static GuestSyscallResult getrusage_ia32(Ia32 *c) {
    uint64_t wide = scratch(c, sizeof(Rusage64));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 98, sx(c->a[0]), wide, 0, 0, 0, 0);
    if (failed(r)) return r;
    return rusage_out(c, wide, c->a[1]) ? value(-LINUX_EFAULT) : r;
}

// clone (CLONE_BACKWARDS: flags, stack, parent_tid, tls, child_tid) as x86-64's order.
static GuestSyscallResult clone_ia32(Ia32 *c) { return x86(c, 56, c->a[0], c->a[1], c->a[2], c->a[4], c->a[3], 0); }

typedef struct { uint32_t cur, max; } Rlimit32;

static GuestSyscallResult getrlimit_ia32(Ia32 *c) {
    uint64_t wide = scratch(c, 16);
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 97, c->a[0], wide, 0, 0, 0, 0);
    if (failed(r)) return r;
    uint64_t limit[2];
    if (in(c, wide, limit, sizeof(limit))) return value(-LINUX_EFAULT);
    Rlimit32 n = {limit[0] > 0xffffffffu ? 0xffffffffu : (uint32_t)limit[0],
                  limit[1] > 0xffffffffu ? 0xffffffffu : (uint32_t)limit[1]};
    return out(c, c->a[1], &n, sizeof(n)) ? value(-LINUX_EFAULT) : r;
}

static GuestSyscallResult setrlimit_ia32(Ia32 *c) {
    Rlimit32 n;
    if (in(c, c->a[1], &n, sizeof(n))) return value(-LINUX_EFAULT);
    uint64_t limit[2] = {n.cur == 0xffffffffu ? UINT64_MAX : n.cur, n.max == 0xffffffffu ? UINT64_MAX : n.max};
    uint64_t wide = put(c, limit, sizeof(limit));
    return wide ? x86(c, 160, c->a[0], wide, 0, 0, 0, 0) : value(-LINUX_EFAULT);
}

typedef struct {
    int32_t uptime;
    uint32_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint32_t totalhigh, freehigh, mem_unit;
    char reserved[8];
} Sysinfo32;
typedef struct {
    int64_t uptime;
    uint64_t loads[3], totalram, freeram, sharedram, bufferram, totalswap, freeswap;
    uint16_t procs, pad;
    uint64_t totalhigh, freehigh;
    uint32_t mem_unit;
    char reserved[4];
} Sysinfo64;
_Static_assert(sizeof(Sysinfo32) == 64 && sizeof(Sysinfo64) == 112, "struct sysinfo");

// sysinfo: Linux's compat_sysinfo scales the memory counts by a larger mem_unit until they fit.
static GuestSyscallResult sysinfo_ia32(Ia32 *c) {
    uint64_t wide = scratch(c, sizeof(Sysinfo64));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 99, wide, 0, 0, 0, 0, 0);
    if (failed(r)) return r;
    Sysinfo64 s;
    if (in(c, wide, &s, sizeof(s))) return value(-LINUX_EFAULT);
    uint64_t counts = s.totalram | s.freeram | s.sharedram | s.bufferram | s.totalswap | s.freeswap | s.totalhigh |
                      s.freehigh;
    unsigned shift = 0;
    if (counts >> 32)
        while (s.mem_unit < 4096) s.mem_unit <<= 1, ++shift;
    Sysinfo32 n = {.uptime = (int32_t)s.uptime, .loads = {(uint32_t)s.loads[0], (uint32_t)s.loads[1], (uint32_t)s.loads[2]},
                   .totalram = (uint32_t)(s.totalram >> shift), .freeram = (uint32_t)(s.freeram >> shift),
                   .sharedram = (uint32_t)(s.sharedram >> shift), .bufferram = (uint32_t)(s.bufferram >> shift),
                   .totalswap = (uint32_t)(s.totalswap >> shift), .freeswap = (uint32_t)(s.freeswap >> shift),
                   .procs = s.procs, .totalhigh = (uint32_t)(s.totalhigh >> shift),
                   .freehigh = (uint32_t)(s.freehigh >> shift), .mem_unit = s.mem_unit};
    return out(c, c->a[0], &n, sizeof(n)) ? value(-LINUX_EFAULT) : r;
}

static GuestSyscallResult times_ia32(Ia32 *c) {
    uint64_t wide = c->a[0] ? scratch(c, 32) : 0;
    if (c->a[0] && !wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 100, wide, 0, 0, 0, 0, 0);
    if (r.exited || r.value == -LINUX_EFAULT || !wide) return r;
    int64_t t[4];
    if (in(c, wide, t, sizeof(t))) return value(-LINUX_EFAULT);
    int32_t n[4] = {(int32_t)t[0], (int32_t)t[1], (int32_t)t[2], (int32_t)t[3]};
    return out(c, c->a[0], n, sizeof(n)) ? value(-LINUX_EFAULT) : value((int32_t)r.value);
}

// time(2): x86-64's into nothing, IA-32's 32-bit time_t out.
static GuestSyscallResult time_ia32(Ia32 *c) {
    GuestSyscallResult r = x86(c, 201, 0, 0, 0, 0, 0, 0);
    if (failed(r)) return r;
    int32_t t = (int32_t)r.value;
    if (c->a[0] && out(c, c->a[0], &t, sizeof(t))) return value(-LINUX_EFAULT);
    return value(t);
}

// The sigevent of timer_create: sigev_value is 32 bits wide, the union's pointers too.
static GuestSyscallResult timer_create_ia32(Ia32 *c) {
    uint64_t event = 0;
    if (c->a[1]) {
        unsigned char narrow[64], wide[64] = {0};
        if (in(c, c->a[1], narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
        uint32_t sigval, function, attribute;
        memcpy(&sigval, narrow, 4);
        uint64_t wide_value = sigval;
        memcpy(wide, &wide_value, 8);
        memcpy(wide + 8, narrow + 4, 8); // signo, notify
        memcpy(&function, narrow + 12, 4); // the thread id, or the function
        memcpy(&attribute, narrow + 16, 4);
        uint64_t fn = function, attr = attribute;
        memcpy(wide + 16, &fn, 8);
        memcpy(wide + 24, &attr, 8);
        if (!(event = put(c, wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    return x86(c, 222, c->a[0], event, c->a[2], 0, 0, 0);
}

// ---- Futexes ------------------------------------------------------------------------------------

static GuestSyscallResult futex_ia32(Ia32 *c, int time64) {
    enum { WAIT = 0, LOCK_PI = 6, WAIT_BITSET = 9, WAIT_REQUEUE_PI = 11, LOCK_PI2 = 13 };
    unsigned op = (unsigned)c->a[1] & 127;
    int timed = op == WAIT || op == LOCK_PI || op == WAIT_BITSET || op == WAIT_REQUEUE_PI || op == LOCK_PI2;
    uint64_t timeout = c->a[3];
    if (timed && timeout && !time64 && timespec_in(c, c->a[3], &timeout)) return value(-LINUX_EFAULT);
    return x86(c, 202, c->a[0], c->a[1], c->a[2], timeout, c->a[4], c->a[5]);
}

// ---- execve -------------------------------------------------------------------------------------

// argv and envp are vectors of 32-bit pointers, which the call reads so (KernelTask.compat_call).
static GuestSyscallResult execve_ia32(Ia32 *c, int at) {
    return at ? x86(c, 322, sx(c->a[0]), c->a[1], c->a[2], c->a[3], c->a[4], 0)
              : x86(c, 59, c->a[0], c->a[1], c->a[2], 0, 0, 0);
}

// ---- Sockets ------------------------------------------------------------------------------------

typedef struct { uint32_t name, namelen, iov, iovlen, control, controllen, flags; } Msghdr32;
typedef struct {
    uint64_t name;
    uint32_t namelen, pad0;
    uint64_t iov, iovlen, control, controllen;
    int32_t flags, pad1;
} Msghdr64;
_Static_assert(sizeof(Msghdr32) == 28 && sizeof(Msghdr64) == 56, "struct msghdr");

static size_t align4(size_t n) { return (n + 3) & ~(size_t)3; }
static size_t align8(size_t n) { return (n + 7) & ~(size_t)7; }

// IA-32's control messages (struct cmsghdr {u32 len; s32 level, type}, data aligned to 4) as
// x86-64's (u64 len, data aligned to 8), into scratch: Linux's cmsghdr_from_user_compat_to_kern.
static int control_in(Ia32 *c, uint64_t from, uint64_t size, uint64_t *to, uint64_t *to_size) {
    *to = 0, *to_size = 0;
    if (!from || !size) return 0;
    unsigned char narrow[4096], wide[8192];
    if (size > sizeof(narrow)) return -LINUX_ENOBUFS;
    if (in(c, from, narrow, size)) return -LINUX_EFAULT;
    size_t at = 0, written = 0;
    while (at + 12 <= size) {
        uint32_t length;
        int32_t level, type;
        memcpy(&length, narrow + at, 4);
        memcpy(&level, narrow + at + 4, 4);
        memcpy(&type, narrow + at + 8, 4);
        if (length < 12 || at + length > size) return -LINUX_EINVAL;
        size_t data = length - 12, record = align8(16 + data);
        if (written + record > sizeof(wide)) return -LINUX_ENOBUFS;
        uint64_t wide_length = 16 + data;
        memset(wide + written, 0, record);
        memcpy(wide + written, &wide_length, 8);
        memcpy(wide + written + 8, &level, 4);
        memcpy(wide + written + 12, &type, 4);
        memcpy(wide + written + 16, narrow + at + 12, data);
        written += record;
        at += align4(length);
    }
    if (!written) return 0;
    *to_size = written;
    return (*to = put(c, wide, written)) ? 0 : -LINUX_EFAULT;
}

// x86-64's control messages back as IA-32's, into the caller's buffer of `room` bytes: its
// length used, and MSG_CTRUNC in *flags where they did not fit (Linux's put_cmsg_compat).
static int control_out(Ia32 *c, uint64_t wide_at, uint64_t wide_size, uint64_t to, uint64_t room, uint32_t *used,
                       int32_t *flags) {
    enum { MSG_CTRUNC = 8 };
    *used = 0;
    if (!wide_size) return 0;
    unsigned char wide[8192], narrow[8192];
    if (wide_size > sizeof(wide)) wide_size = sizeof(wide);
    if (in(c, wide_at, wide, wide_size)) return -LINUX_EFAULT;
    size_t at = 0, written = 0;
    while (at + 16 <= wide_size) {
        uint64_t length;
        int32_t level, type;
        memcpy(&length, wide + at, 8);
        memcpy(&level, wide + at + 8, 4);
        memcpy(&type, wide + at + 12, 4);
        if (length < 16 || at + length > wide_size) break;
        size_t data = (size_t)length - 16, record = 12 + data;
        if (written + record > room || written + align4(record) > sizeof(narrow)) {
            *flags |= MSG_CTRUNC;
            break;
        }
        uint32_t narrow_length = (uint32_t)record;
        memset(narrow + written, 0, align4(record));
        memcpy(narrow + written, &narrow_length, 4);
        memcpy(narrow + written + 4, &level, 4);
        memcpy(narrow + written + 8, &type, 4);
        memcpy(narrow + written + 12, wide + at + 16, data);
        written += align4(record) <= room ? align4(record) : record;
        at += align8((size_t)length);
    }
    if (written && out(c, to, narrow, written)) return -LINUX_EFAULT;
    *used = (uint32_t)written;
    return 0;
}

// A struct msghdr in IA-32's layout as x86-64's, with its iovec and control messages, in scratch.
// Into *wide_at when it is not 0 (an element of a vector of them), else into scratch of its own.
static int msghdr_in(Ia32 *c, uint64_t from, Msghdr32 *narrow, uint64_t *wide_at, int receiving) {
    if (in(c, from, narrow, sizeof(*narrow))) return -LINUX_EFAULT;
    Msghdr64 wide = {.name = narrow->name, .namelen = narrow->namelen, .iovlen = narrow->iovlen,
                     .flags = (int32_t)narrow->flags};
    int error = iovec_in(c, narrow->iov, narrow->iovlen, &wide.iov);
    if (error) return error;
    if (receiving) {
        // Room for the control messages as x86-64's: each record can grow by 4 bytes, and 8 for alignment.
        uint64_t room = narrow->controllen ? narrow->controllen * 2 + 64 : 0;
        if (room && !(wide.control = scratch(c, room))) return -LINUX_EFAULT;
        wide.controllen = room;
    } else {
        error = control_in(c, narrow->control, narrow->controllen, &wide.control, &wide.controllen);
        if (error) return error;
    }
    if (*wide_at) return out(c, *wide_at, &wide, sizeof(wide));
    return (*wide_at = put(c, &wide, sizeof(wide))) ? 0 : -LINUX_EFAULT;
}

// After recvmsg: the name's length, the flags and the control messages back into IA-32's msghdr.
static int msghdr_out(Ia32 *c, uint64_t wide_at, uint64_t to, const Msghdr32 *narrow) {
    Msghdr64 wide;
    if (in(c, wide_at, &wide, sizeof(wide))) return -LINUX_EFAULT;
    Msghdr32 back = *narrow;
    back.namelen = wide.namelen;
    int32_t flags = wide.flags;
    uint32_t used = 0;
    int error = control_out(c, wide.control, wide.controllen, narrow->control, narrow->controllen, &used, &flags);
    if (error) return error;
    back.controllen = used;
    back.flags = (uint32_t)flags;
    return out(c, to, &back, sizeof(back));
}

static GuestSyscallResult sendmsg_ia32(Ia32 *c, uint64_t fd, uint64_t message, uint64_t flags) {
    Msghdr32 narrow;
    uint64_t wide = 0;
    int error = msghdr_in(c, message, &narrow, &wide, 0);
    return error ? value(error) : x86(c, 46, sx(fd), wide, flags, 0, 0, 0);
}

static GuestSyscallResult recvmsg_ia32(Ia32 *c, uint64_t fd, uint64_t message, uint64_t flags) {
    Msghdr32 narrow;
    uint64_t wide = 0;
    int error = msghdr_in(c, message, &narrow, &wide, 1);
    if (error) return value(error);
    GuestSyscallResult r = x86(c, 47, sx(fd), wide, flags, 0, 0, 0);
    if (failed(r)) return r;
    error = msghdr_out(c, wide, message, &narrow);
    return error ? value(error) : r;
}

// sendmmsg and recvmmsg: IA-32's vector of struct mmsghdr (a msghdr and its length, 32 bytes) as
// x86-64's (64), one call of x86-64's, which goes on where it waited (a stream that takes a
// message in parts) as Linux's does; then each message's length, and what recvmsg gives back, in
// IA-32's. recvmmsg's timeout is a struct timespec (`time64`: __kernel_timespec, as x86-64's).
enum { MMSG_NARROW = 32, MMSG_WIDE = 64 };

// Messages [from, to) are done: their lengths, and what recvmsg gave back, into IA-32's vector.
static int mmsg_out(Ia32 *c, uint64_t wide, uint64_t vector, uint64_t from, uint64_t to, int receiving) {
    for (uint64_t i = from; i < to; ++i) {
        uint32_t length;
        if (in(c, wide + i * MMSG_WIDE + 56, &length, sizeof(length)) ||
            out(c, vector + i * MMSG_NARROW + 28, &length, sizeof(length)))
            return -LINUX_EFAULT;
        if (!receiving) continue;
        Msghdr32 narrow;
        int error = in(c, vector + i * MMSG_NARROW, &narrow, sizeof(narrow));
        if (!error) error = msghdr_out(c, wide + i * MMSG_WIDE, vector + i * MMSG_NARROW, &narrow);
        if (error) return error;
    }
    return 0;
}

// A batch that parks (core/event/park.h, "parts") runs again from the message it waited in, the
// ones before it done for good: those are written back as it parks, and the vector is built again
// from IA-32's, their lengths included, so that what is written back again is what was.
static GuestSyscallResult mmsg_ia32(Ia32 *c, uint64_t fd, uint64_t vector, uint64_t count, uint64_t flags,
                                    uint64_t timeout, int receiving, int time64) {
    enum { UIO_MAXIOV = 1024 };
    if (count > UIO_MAXIOV) count = UIO_MAXIOV;
    uint64_t wide = count ? scratch(c, count * MMSG_WIDE) : 0, wide_timeout = timeout;
    if (count && !wide) return value(-LINUX_EFAULT);
    for (uint64_t i = 0; i < count; ++i) {
        Msghdr32 narrow;
        uint64_t at = wide + i * MMSG_WIDE;
        int error = msghdr_in(c, vector + i * MMSG_NARROW, &narrow, &at, receiving);
        uint32_t length[2] = {0, 0};
        if (!error) error = in(c, vector + i * MMSG_NARROW + 28, &length[0], sizeof(length[0]));
        if (!error) error = out(c, at + 56, length, sizeof(length));
        if (error) return value(error);
    }
    if (receiving && timeout && !time64 && timespec_in(c, timeout, &wide_timeout)) return value(-LINUX_EFAULT);
    GuestSyscallResult r = receiving ? x86(c, 299, sx(fd), wide, count, flags, wide_timeout, 0)
                                     : x86(c, 307, sx(fd), wide, count, flags, 0, 0);
    if (!r.exited && r.value == KERNEL_PARK) {
        uint64_t done = c->task->park.part < count ? c->task->park.part : count;
        int error = mmsg_out(c, wide, vector, 0, done, receiving);
        return error ? value(error) : r;
    }
    if (failed(r)) return r;
    int error = mmsg_out(c, wide, vector, 0, (uint64_t)r.value, receiving);
    if (!error && receiving && timeout && !time64) error = timespec_out(c, wide_timeout, timeout);
    return error ? value(error) : r;
}

typedef struct { uint16_t len, pad; uint32_t filter; } Fprog32;

// A struct sock_fprog in IA-32's layout as x86-64's ({u16 len; u64 filter}).
static uint64_t fprog_in(Ia32 *c, uint64_t from) {
    Fprog32 narrow;
    if (in(c, from, &narrow, sizeof(narrow))) return 0;
    uint64_t wide[2] = {narrow.len, narrow.filter};
    return put(c, wide, sizeof(wide));
}

static GuestSyscallResult setsockopt_ia32(Ia32 *c, uint64_t fd, uint64_t level, uint64_t name, uint64_t value_at,
                                          uint64_t length) {
    enum { SOL_SOCKET = 1, SO_RCVTIMEO = 20, SO_SNDTIMEO = 21, SO_ATTACH_FILTER = 26, SO_ATTACH_REUSEPORT_CBPF = 51 };
    if ((uint32_t)level == SOL_SOCKET && ((uint32_t)name == SO_RCVTIMEO || (uint32_t)name == SO_SNDTIMEO)) {
        if (length < sizeof(Timeval32)) return value(-LINUX_EINVAL);
        uint64_t wide;
        if (timeval_in(c, value_at, &wide, 1)) return value(-LINUX_EFAULT);
        return x86(c, 54, sx(fd), level, name, wide, sizeof(Timeval64), 0);
    }
    if ((uint32_t)level == SOL_SOCKET && ((uint32_t)name == SO_ATTACH_FILTER || (uint32_t)name == SO_ATTACH_REUSEPORT_CBPF)) {
        if (length < sizeof(Fprog32)) return value(-LINUX_EINVAL);
        uint64_t wide = fprog_in(c, value_at);
        return wide ? x86(c, 54, sx(fd), level, name, wide, 16, 0) : value(-LINUX_EFAULT);
    }
    return x86(c, 54, sx(fd), level, name, value_at, length, 0);
}

static GuestSyscallResult getsockopt_ia32(Ia32 *c, uint64_t fd, uint64_t level, uint64_t name, uint64_t value_at,
                                          uint64_t length_at) {
    enum { SOL_SOCKET = 1, SO_RCVTIMEO = 20, SO_SNDTIMEO = 21 };
    if ((uint32_t)level != SOL_SOCKET || ((uint32_t)name != SO_RCVTIMEO && (uint32_t)name != SO_SNDTIMEO))
        return x86(c, 55, sx(fd), level, name, value_at, length_at, 0);
    uint32_t length;
    if (in(c, length_at, &length, sizeof(length))) return value(-LINUX_EFAULT);
    if (length < sizeof(Timeval32)) return value(-LINUX_EINVAL);
    uint32_t wide_length = sizeof(Timeval64);
    uint64_t wide = scratch(c, sizeof(Timeval64)), wide_length_at = put(c, &wide_length, sizeof(wide_length));
    if (!wide || !wide_length_at) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 55, sx(fd), level, name, wide, wide_length_at, 0);
    if (failed(r)) return r;
    length = sizeof(Timeval32);
    if (timeval_out(c, wide, value_at, 1) || out(c, length_at, &length, sizeof(length))) return value(-LINUX_EFAULT);
    return r;
}

// socketcall(call, args): IA-32's one entry for the socket calls, its arguments an array of words.
static GuestSyscallResult socketcall_ia32(Ia32 *c) {
    static const unsigned char counts[21] = {0, 3, 3, 3, 2, 3, 3, 3, 4, 4, 4, 6, 6, 2, 5, 5, 3, 3, 4, 5, 4};
    uint32_t call = (uint32_t)c->a[0];
    if (call < 1 || call > 20) return value(-LINUX_EINVAL);
    uint32_t words[6] = {0};
    if (in(c, c->a[1], words, counts[call] * sizeof(uint32_t))) return value(-LINUX_EFAULT);
    uint64_t a[6];
    for (int i = 0; i < 6; ++i) a[i] = words[i];
    uint64_t fd = sx(a[0]);
    switch (call) {
    case 1: return x86(c, 41, a[0], a[1], a[2], 0, 0, 0);       // socket
    case 2: return x86(c, 49, fd, a[1], a[2], 0, 0, 0);         // bind
    case 3: return x86(c, 42, fd, a[1], a[2], 0, 0, 0);         // connect
    case 4: return x86(c, 50, fd, sx(a[1]), 0, 0, 0, 0);        // listen
    case 5: return x86(c, 43, fd, a[1], a[2], 0, 0, 0);         // accept
    case 6: return x86(c, 51, fd, a[1], a[2], 0, 0, 0);         // getsockname
    case 7: return x86(c, 52, fd, a[1], a[2], 0, 0, 0);         // getpeername
    case 8: return x86(c, 53, a[0], a[1], a[2], a[3], 0, 0);    // socketpair
    case 9: return x86(c, 44, fd, a[1], a[2], a[3], 0, 0);      // send
    case 10: return x86(c, 45, fd, a[1], a[2], a[3], 0, 0);     // recv
    case 11: return x86(c, 44, fd, a[1], a[2], a[3], a[4], a[5]); // sendto
    case 12: return x86(c, 45, fd, a[1], a[2], a[3], a[4], a[5]); // recvfrom
    case 13: return x86(c, 48, fd, a[1], 0, 0, 0, 0);           // shutdown
    case 14: return setsockopt_ia32(c, a[0], a[1], a[2], a[3], a[4]);
    case 15: return getsockopt_ia32(c, a[0], a[1], a[2], a[3], a[4]);
    case 16: return sendmsg_ia32(c, a[0], a[1], a[2]);
    case 17: return recvmsg_ia32(c, a[0], a[1], a[2]);
    case 18: return x86(c, 288, fd, a[1], a[2], a[3], 0, 0);    // accept4
    case 19: return mmsg_ia32(c, a[0], a[1], a[2], a[3], a[4], 1, 0);
    default: return mmsg_ia32(c, a[0], a[1], a[2], a[3], 0, 0, 0);
    }
}

// ---- System V IPC -------------------------------------------------------------------------------
//
// IA-32 reaches it through ipc(2), one entry for all of it, and since Linux 5.1 through calls of
// its own. The structures of IPC_STAT and IPC_SET are those of IPC_64 (struct compat_ipc64_perm
// and the *64_ds after it: 32-bit longs, each time in two words), which C libraries ask for; the
// older layouts, of a cmd without IPC_64, are not converted (EINVAL, refactor/57-ia32.md). A
// message's mtype is a 32-bit long.

enum {
    IPC_64 = 0x100, IPC_SET = 1, IPC_STAT = 2, IPC_INFO = 3,
    SEM_STAT = 18, SEM_INFO = 19, SEM_STAT_ANY = 20,
    MSG_STAT = 11, MSG_INFO = 12, MSG_STAT_ANY = 13,
    SHM_STAT = 13, SHM_INFO = 14, SHM_STAT_ANY = 15,
};

typedef struct { int32_t key; uint32_t uid, gid, cuid, cgid; uint16_t mode, pad1, seq, pad2; uint32_t unused[2]; } Perm32;
typedef struct { int32_t key; uint32_t uid, gid, cuid, cgid; uint16_t mode, pad1, seq, pad2; uint64_t unused[2]; } Perm64;
_Static_assert(sizeof(Perm32) == 36 && sizeof(Perm64) == 48, "struct ipc64_perm");

static Perm32 perm_narrow(const Perm64 *w) {
    return (Perm32){w->key, w->uid, w->gid, w->cuid, w->cgid, w->mode, 0, w->seq, 0, {0, 0}};
}
static Perm64 perm_wide(const Perm32 *n) {
    return (Perm64){n->key, n->uid, n->gid, n->cuid, n->cgid, n->mode, 0, n->seq, 0, {0, 0}};
}

// The x86-64 structure of each kind's IPC_STAT, and IA-32's, as words: the perm, then each field
// a long (IA-32: one word; a time two, the second its high half), an int, or a word x86-64's
// has and IA-32's not (semid64_ds's after each time, arch/x86/include/uapi/asm/sembuf.h).
enum { F_LONG = 1, F_TIME = 2, F_INT = 3, F_PAD = 4 };
static const unsigned char sem_fields[] = {F_TIME, F_PAD, F_TIME, F_PAD, F_LONG, F_LONG, F_LONG};
static const unsigned char msg_fields[] = {F_TIME, F_TIME, F_TIME, F_LONG, F_LONG, F_LONG, F_INT, F_INT, F_LONG, F_LONG};
static const unsigned char shm_fields[] = {F_LONG, F_TIME, F_TIME, F_TIME, F_INT, F_INT, F_LONG, F_LONG, F_LONG};

// A *64_ds between layouts: `to_narrow`, x86-64's at `wide` into IA-32's at `narrow`; else back.
static void ipc_ds_convert(unsigned char *wide, unsigned char *narrow, const unsigned char *fields, size_t count,
                           int to_narrow) {
    if (to_narrow) {
        Perm32 p = perm_narrow((const Perm64 *)(void *)wide);
        memcpy(narrow, &p, sizeof(p));
    } else {
        Perm32 p;
        memcpy(&p, narrow, sizeof(p));
        Perm64 w = perm_wide(&p);
        memcpy(wide, &w, sizeof(w));
    }
    size_t at_w = sizeof(Perm64), at_n = sizeof(Perm32);
    for (size_t i = 0; i < count; ++i) {
        if (fields[i] == F_INT) {
            if (to_narrow) memcpy(narrow + at_n, wide + at_w, 4);
            else memcpy(wide + at_w, narrow + at_n, 4);
            at_w += 4, at_n += 4;
            continue;
        }
        if (fields[i] == F_PAD) {
            at_w += 8;
            continue;
        }
        uint64_t v = 0;
        if (to_narrow) {
            memcpy(&v, wide + at_w, 8);
            uint32_t low = (uint32_t)v, high = (uint32_t)(v >> 32);
            memcpy(narrow + at_n, &low, 4);
            if (fields[i] == F_TIME) memcpy(narrow + at_n + 4, &high, 4);
        } else {
            uint32_t low = 0, high = 0;
            memcpy(&low, narrow + at_n, 4);
            if (fields[i] == F_TIME) memcpy(&high, narrow + at_n + 4, 4);
            v = (uint64_t)high << 32 | low;
            memcpy(wide + at_w, &v, 8);
        }
        at_w += 8, at_n += fields[i] == F_TIME ? 8 : 4;
    }
}

// semctl, msgctl, shmctl (`kind` 's', 'm', 'h'): `buffer` is the structure, or for semctl the
// union semun's 32-bit value, whose pointer is the structure for the STAT and SET commands.
static GuestSyscallResult ipcctl_ia32(Ia32 *c, char kind, uint64_t id, uint64_t semnum, uint64_t cmd_raw,
                                      uint64_t buffer) {
    uint32_t cmd = (uint32_t)cmd_raw & ~(uint32_t)IPC_64;
    const unsigned char *fields = kind == 's' ? sem_fields : kind == 'm' ? msg_fields : shm_fields;
    size_t count = kind == 's' ? sizeof(sem_fields) : kind == 'm' ? sizeof(msg_fields) : sizeof(shm_fields);
    size_t wide_size = kind == 's' ? 104 : kind == 'm' ? 120 : 112;
    size_t narrow_size = kind == 's' ? 64 : kind == 'm' ? 88 : 84;
    int stat = cmd == IPC_STAT || (kind == 's' && (cmd == SEM_STAT || cmd == SEM_STAT_ANY)) ||
               (kind == 'm' && (cmd == MSG_STAT || cmd == MSG_STAT_ANY)) ||
               (kind == 'h' && (cmd == SHM_STAT || cmd == SHM_STAT_ANY));
    // shmctl's IPC_INFO and SHM_INFO: struct shminfo64 (nine longs) and struct shm_info (an int and
    // five longs). The other kinds' are ints alone, the same in both.
    int shm_info = kind == 'h' && (cmd == IPC_INFO || cmd == SHM_INFO);
    uint64_t number = kind == 's' ? 66 : kind == 'm' ? 71 : 31;
    uint64_t args[4] = {sx(id), kind == 's' ? sx(semnum) : cmd | IPC_64, kind == 's' ? cmd | IPC_64 : buffer, buffer};
    int slot = kind == 's' ? 3 : 2;
    if ((stat || cmd == IPC_SET) && !((uint32_t)cmd_raw & IPC_64)) return value(-LINUX_EINVAL);
    if (!stat && cmd != IPC_SET && !shm_info) return x86(c, number, args[0], args[1], args[2], args[3], 0, 0);
    unsigned char wide[120] = {0}, narrow[88] = {0};
    if (shm_info) wide_size = cmd == IPC_INFO ? 72 : 48;
    uint64_t at = scratch(c, wide_size);
    if (!at) return value(-LINUX_EFAULT);
    if (cmd == IPC_SET) {
        if (in(c, buffer, narrow, narrow_size)) return value(-LINUX_EFAULT);
        ipc_ds_convert(wide, narrow, fields, count, 0);
        if (out(c, at, wide, wide_size)) return value(-LINUX_EFAULT);
    }
    args[slot] = at;
    GuestSyscallResult r = x86(c, number, args[0], args[1], args[2], args[3], 0, 0);
    if (failed(r) || cmd == IPC_SET) return r;
    if (in(c, at, wide, wide_size)) return value(-LINUX_EFAULT);
    if (shm_info) {
        // IPC_INFO: nine longs; SHM_INFO: an int (then padding), five longs.
        uint32_t words[9];
        size_t n = cmd == IPC_INFO ? 9 : 6;
        for (size_t i = 0; i < n; ++i) {
            uint64_t v;
            memcpy(&v, wide + i * 8, 8);
            words[i] = (uint32_t)v;
        }
        return out(c, buffer, words, n * 4) ? value(-LINUX_EFAULT) : r;
    }
    ipc_ds_convert(wide, narrow, fields, count, 1);
    return out(c, buffer, narrow, narrow_size) ? value(-LINUX_EFAULT) : r;
}

// msgsnd: struct msgbuf {long mtype; char mtext[]} with a 32-bit mtype, as x86-64's in scratch.
static GuestSyscallResult msgsnd_ia32(Ia32 *c, uint64_t id, uint64_t message, uint64_t size, uint64_t flags) {
    if ((int32_t)size < 0) return value(-LINUX_EINVAL);
    uint64_t at = scratch(c, 8 + size);
    if (!at) return value(-LINUX_EFAULT);
    int32_t type;
    unsigned char bytes[4096];
    if (in(c, message, &type, sizeof(type))) return value(-LINUX_EFAULT);
    int64_t wide_type = type;
    if (out(c, at, &wide_type, sizeof(wide_type))) return value(-LINUX_EFAULT);
    for (uint64_t done = 0; done < size;) {
        size_t piece = size - done < sizeof(bytes) ? (size_t)(size - done) : sizeof(bytes);
        if (in(c, message + 4 + done, bytes, piece) || out(c, at + 8 + done, bytes, piece)) return value(-LINUX_EFAULT);
        done += piece;
    }
    return x86(c, 69, sx(id), at, size, flags, 0, 0);
}

static GuestSyscallResult msgrcv_ia32(Ia32 *c, uint64_t id, uint64_t message, uint64_t size, uint64_t type,
                                      uint64_t flags) {
    if ((int32_t)size < 0) return value(-LINUX_EINVAL);
    uint64_t at = scratch(c, 8 + size);
    if (!at) return value(-LINUX_EFAULT);
    GuestSyscallResult r = x86(c, 70, sx(id), at, size, sx(type), flags, 0);
    if (failed(r)) return r;
    int64_t wide_type;
    unsigned char bytes[4096];
    if (in(c, at, &wide_type, sizeof(wide_type))) return value(-LINUX_EFAULT);
    int32_t narrow_type = (int32_t)wide_type;
    if (out(c, message, &narrow_type, sizeof(narrow_type))) return value(-LINUX_EFAULT);
    for (uint64_t done = 0; done < (uint64_t)r.value;) {
        size_t piece = (uint64_t)r.value - done < sizeof(bytes) ? (size_t)((uint64_t)r.value - done) : sizeof(bytes);
        if (in(c, at + 8 + done, bytes, piece) || out(c, message + 4 + done, bytes, piece)) return value(-LINUX_EFAULT);
        done += piece;
    }
    return r;
}

static GuestSyscallResult semtimedop_ia32(Ia32 *c, uint64_t id, uint64_t ops, uint64_t count, uint64_t timeout) {
    uint64_t wide = 0;
    if (timeout && timespec_in(c, timeout, &wide)) return value(-LINUX_EFAULT);
    return x86(c, 220, sx(id), ops, count, wide, 0, 0);
}

// shmat: the address it attached at, which ipc(2) stores at `result` (a 32-bit word).
static GuestSyscallResult shmat_ia32(Ia32 *c, uint64_t id, uint64_t address, uint64_t flags, uint64_t result) {
    GuestSyscallResult r = x86(c, 30, sx(id), address, flags, 0, 0, 0);
    if (failed(r) || !result) return r;
    uint32_t at = (uint32_t)r.value;
    return out(c, result, &at, sizeof(at)) ? value(-LINUX_EFAULT) : value(0);
}

// ipc(call, first, second, third, ptr, fifth): the call's version in its high half.
static GuestSyscallResult ipc_ia32(Ia32 *c) {
    enum { SEMOP = 1, SEMGET, SEMCTL, SEMTIMEDOP, MSGSND = 11, MSGRCV, MSGGET, MSGCTL, SHMAT = 21, SHMDT, SHMGET, SHMCTL };
    uint32_t call = (uint32_t)c->a[0] & 0xffff, version = (uint32_t)c->a[0] >> 16;
    uint64_t first = c->a[1], second = c->a[2], third = c->a[3], ptr = c->a[4], fifth = c->a[5];
    switch (call) {
    case SEMOP: return semtimedop_ia32(c, first, ptr, second, 0);
    case SEMTIMEDOP: return semtimedop_ia32(c, first, ptr, second, fifth);
    case SEMGET: return x86(c, 64, sx(first), sx(second), third, 0, 0, 0);
    case SEMCTL: { // the union semun is at ptr
        uint32_t arg;
        if (!ptr || in(c, ptr, &arg, sizeof(arg))) return value(-LINUX_EFAULT);
        return ipcctl_ia32(c, 's', first, second, third, arg);
    }
    case MSGSND: return msgsnd_ia32(c, first, ptr, second, third);
    case MSGRCV:
        if (!version) { // struct ipc_kludge {msgp, msgtyp}
            uint32_t kludge[2];
            if (!ptr || in(c, ptr, kludge, sizeof(kludge))) return value(-LINUX_EFAULT);
            return msgrcv_ia32(c, first, kludge[0], second, kludge[1], third);
        }
        return msgrcv_ia32(c, first, ptr, second, fifth, third);
    case MSGGET: return x86(c, 68, sx(first), sx(second), 0, 0, 0, 0);
    case MSGCTL: return ipcctl_ia32(c, 'm', first, 0, second, ptr);
    case SHMAT: return version == 1 ? value(-LINUX_EINVAL) : shmat_ia32(c, first, ptr, second, third);
    case SHMDT: return x86(c, 67, ptr, 0, 0, 0, 0, 0);
    case SHMGET: return x86(c, 29, sx(first), second, sx(third), 0, 0, 0);
    case SHMCTL: return ipcctl_ia32(c, 'h', first, 0, second, ptr);
    default: return value(-LINUX_ENOSYS);
    }
}

// ---- Thread areas, seccomp, prctl ---------------------------------------------------------------

static GuestSyscallResult thread_area_ia32(Ia32 *c, int set) {
    const HostTask *tasks = c->task->process->host ? c->task->process->host->task : NULL;
    if (!tasks || !tasks->tls_area) return value(-LINUX_ENOSYS);
    LinuxUserDesc desc;
    if (in(c, c->a[0], &desc, sizeof(desc))) return value(-LINUX_EFAULT);
    int32_t asked = desc.entry;
    int64_t result = tasks->tls_area(c->task, set, &desc);
    if (result) return value(result);
    // set_thread_area writes back the entry it allocated; get_thread_area the whole descriptor.
    if (set && asked != -1) return value(0);
    return value(out(c, c->a[0], &desc, set ? sizeof(desc.entry) : sizeof(desc)));
}

static GuestSyscallResult seccomp_ia32(Ia32 *c) {
    enum { SET_MODE_FILTER = 1 };
    if ((uint32_t)c->a[0] != SET_MODE_FILTER || !c->a[2]) return x86(c, 317, c->a[0], c->a[1], c->a[2], 0, 0, 0);
    uint64_t wide = fprog_in(c, c->a[2]);
    return wide ? x86(c, 317, c->a[0], c->a[1], wide, 0, 0, 0) : value(-LINUX_EFAULT);
}

static GuestSyscallResult prctl_ia32(Ia32 *c) {
    enum { PR_SET_SECCOMP = 22, SECCOMP_MODE_FILTER = 2 };
    if ((uint32_t)c->a[0] == PR_SET_SECCOMP && (uint32_t)c->a[1] == SECCOMP_MODE_FILTER && c->a[2]) {
        uint64_t wide = fprog_in(c, c->a[2]);
        return wide ? x86(c, 157, c->a[0], c->a[1], wide, c->a[3], c->a[4], 0) : value(-LINUX_EFAULT);
    }
    return x86(c, 157, c->a[0], c->a[1], c->a[2], c->a[3], c->a[4], 0);
}

// ---- The table ----------------------------------------------------------------------------------
//
// SAME(nr, name, x86, signed): IA-32's call `nr` is x86-64's `x86`, its arguments zero-extended
// but those in the `signed` mask (bit i: argument i), sign-extended.
// CONV(nr, name, x86): a converter below answers it, under x86-64's `x86` lock class (set_thread_area
// and get_thread_area under arch_prctl's, the x86-64 call that sets a thread's TLS base).
// IA-32's oldstat, oldfstat and oldlstat (struct __old_kernel_stat) are not here: no C library
// since Linux 1.x calls them (refactor/57-ia32.md).
#define S(i) (1u << (i))
#define IA32_CALLS(SAME, CONV)                                                                        \
    SAME(1, exit, 60, S(0))                                                                           \
    SAME(2, fork, 57, 0)                                                                              \
    SAME(3, read, 0, S(0))                                                                            \
    SAME(4, write, 1, S(0))                                                                           \
    SAME(5, open, 2, 0)                                                                               \
    SAME(6, close, 3, S(0))                                                                           \
    CONV(7, waitpid, 61)                                                                              \
    SAME(8, creat, 85, 0)                                                                             \
    SAME(9, link, 86, 0)                                                                              \
    SAME(10, unlink, 87, 0)                                                                           \
    CONV(11, execve, 59)                                                                              \
    SAME(12, chdir, 80, 0)                                                                            \
    CONV(13, time, 201)                                                                               \
    SAME(14, mknod, 133, 0)                                                                           \
    SAME(15, chmod, 90, 0)                                                                            \
    CONV(19, lseek, 8)                                                                                \
    SAME(20, getpid, 39, 0)                                                                           \
    SAME(21, mount, 165, 0)                                                                           \
    SAME(26, ptrace, 101, S(0) | S(1))                                                                \
    SAME(27, alarm, 37, 0)                                                                            \
    SAME(29, pause, 34, 0)                                                                            \
    SAME(33, access, 21, 0)                                                                           \
    SAME(36, sync, 162, 0)                                                                            \
    SAME(37, kill, 62, S(0) | S(1))                                                                   \
    SAME(38, rename, 82, 0)                                                                           \
    SAME(39, mkdir, 83, 0)                                                                            \
    SAME(40, rmdir, 84, 0)                                                                            \
    SAME(41, dup, 32, S(0))                                                                           \
    SAME(42, pipe, 22, 0)                                                                             \
    CONV(43, times, 100)                                                                              \
    SAME(45, brk, 12, 0)                                                                              \
    SAME(51, acct, 163, 0)                                                                            \
    SAME(52, umount2, 166, 0)                                                                         \
    SAME(54, ioctl, 16, S(0))                                                                         \
    CONV(55, fcntl, 72)                                                                               \
    SAME(57, setpgid, 109, S(0) | S(1))                                                               \
    SAME(60, umask, 95, 0)                                                                            \
    SAME(61, chroot, 161, 0)                                                                          \
    SAME(63, dup2, 33, S(0) | S(1))                                                                   \
    SAME(64, getppid, 110, 0)                                                                         \
    SAME(65, getpgrp, 111, 0)                                                                         \
    SAME(66, setsid, 112, 0)                                                                          \
    CONV(67, sigaction, 13)                                                                           \
    CONV(72, sigsuspend, 130)                                                                         \
    CONV(73, sigpending, 127)                                                                         \
    SAME(74, sethostname, 170, 0)                                                                     \
    CONV(75, setrlimit, 160)                                                                          \
    CONV(76, getrlimit, 97)                                                                           \
    CONV(77, getrusage, 98)                                                                           \
    CONV(78, gettimeofday, 96)                                                                        \
    CONV(79, settimeofday, 164)                                                                       \
    SAME(83, symlink, 88, 0)                                                                          \
    SAME(85, readlink, 89, 0)                                                                         \
    SAME(87, swapon, 167, 0)                                                                          \
    SAME(88, reboot, 169, S(0) | S(1))                                                                \
    CONV(90, mmap, 9)                                                                                 \
    SAME(91, munmap, 11, 0)                                                                           \
    CONV(92, truncate, 76)                                                                            \
    CONV(93, ftruncate, 77)                                                                           \
    SAME(94, fchmod, 91, S(0))                                                                        \
    SAME(96, getpriority, 140, S(1))                                                                  \
    SAME(97, setpriority, 141, S(1) | S(2))                                                           \
    CONV(99, statfs, 137)                                                                             \
    CONV(100, fstatfs, 138)                                                                           \
    CONV(102, socketcall, 42)                                                                         \
    SAME(103, syslog, 103, 0)                                                                         \
    CONV(104, setitimer, 38)                                                                          \
    CONV(105, getitimer, 36)                                                                          \
    CONV(106, stat, 4)                                                                             \
    CONV(107, lstat, 6)                                                                            \
    CONV(108, fstat, 5)                                                                            \
    SAME(111, vhangup, 153, 0)                                                                        \
    CONV(114, wait4, 61)                                                                              \
    SAME(115, swapoff, 168, 0)                                                                        \
    CONV(116, sysinfo, 99)                                                                            \
    CONV(117, ipc, 30)                                                                                \
    SAME(118, fsync, 74, S(0))                                                                        \
    CONV(119, sigreturn, 15)                                                                          \
    CONV(120, clone, 56)                                                                              \
    SAME(121, setdomainname, 171, 0)                                                                  \
    SAME(122, uname, 63, 0)                                                                           \
    SAME(125, mprotect, 10, 0)                                                                        \
    CONV(126, sigprocmask, 14)                                                                        \
    SAME(132, getpgid, 121, S(0))                                                                     \
    SAME(133, fchdir, 81, S(0))                                                                       \
    SAME(136, personality, 135, 0)                                                                    \
    CONV(140, _llseek, 8)                                                                             \
    CONV(141, getdents, 217)                                                                          \
    CONV(142, _newselect, 23)                                                                         \
    SAME(143, flock, 73, S(0))                                                                        \
    SAME(144, msync, 26, 0)                                                                           \
    CONV(145, readv, 19)                                                                              \
    CONV(146, writev, 20)                                                                             \
    SAME(147, getsid, 124, S(0))                                                                      \
    SAME(148, fdatasync, 75, S(0))                                                                    \
    SAME(150, mlock, 149, 0)                                                                          \
    SAME(151, munlock, 150, 0)                                                                        \
    SAME(152, mlockall, 151, 0)                                                                       \
    SAME(153, munlockall, 152, 0)                                                                     \
    SAME(154, sched_setparam, 142, S(0))                                                              \
    SAME(155, sched_getparam, 143, S(0))                                                              \
    SAME(156, sched_setscheduler, 144, S(0) | S(1))                                                   \
    SAME(157, sched_getscheduler, 145, S(0))                                                          \
    SAME(158, sched_yield, 24, 0)                                                                     \
    SAME(159, sched_get_priority_max, 146, S(0))                                                      \
    SAME(160, sched_get_priority_min, 147, S(0))                                                      \
    CONV(161, sched_rr_get_interval, 148)                                                             \
    CONV(162, nanosleep, 35)                                                                          \
    SAME(163, mremap, 25, 0)                                                                          \
    SAME(168, poll, 7, S(2))                                                                          \
    CONV(172, prctl, 157)                                                                             \
    CONV(173, rt_sigreturn, 15)                                                                       \
    CONV(174, rt_sigaction, 13)                                                                       \
    SAME(175, rt_sigprocmask, 14, S(0))                                                               \
    SAME(176, rt_sigpending, 127, 0)                                                                  \
    CONV(177, rt_sigtimedwait, 128)                                                                   \
    CONV(178, rt_sigqueueinfo, 129)                                                                   \
    SAME(179, rt_sigsuspend, 130, 0)                                                                  \
    CONV(180, pread64, 17)                                                                            \
    CONV(181, pwrite64, 18)                                                                           \
    SAME(183, getcwd, 79, 0)                                                                          \
    SAME(184, capget, 125, 0)                                                                         \
    SAME(185, capset, 126, 0)                                                                         \
    CONV(186, sigaltstack, 131)                                                                       \
    CONV(187, sendfile, 40)                                                                           \
    SAME(190, vfork, 58, 0)                                                                           \
    CONV(191, ugetrlimit, 97)                                                                         \
    CONV(192, mmap2, 9)                                                                               \
    CONV(193, truncate64, 76)                                                                         \
    CONV(194, ftruncate64, 77)                                                                        \
    CONV(195, stat64, 4)                                                                              \
    CONV(196, lstat64, 6)                                                                             \
    CONV(197, fstat64, 5)                                                                             \
    SAME(198, lchown32, 94, 0)                                                                        \
    SAME(199, getuid32, 102, 0)                                                                       \
    SAME(200, getgid32, 104, 0)                                                                       \
    SAME(201, geteuid32, 107, 0)                                                                      \
    SAME(202, getegid32, 108, 0)                                                                      \
    SAME(203, setreuid32, 113, 0)                                                                     \
    SAME(204, setregid32, 114, 0)                                                                     \
    SAME(205, getgroups32, 115, S(0))                                                                 \
    SAME(206, setgroups32, 116, S(0))                                                                 \
    SAME(207, fchown32, 93, S(0))                                                                     \
    SAME(208, setresuid32, 117, 0)                                                                    \
    SAME(209, getresuid32, 118, 0)                                                                    \
    SAME(210, setresgid32, 119, 0)                                                                    \
    SAME(211, getresgid32, 120, 0)                                                                    \
    SAME(212, chown32, 92, 0)                                                                         \
    SAME(213, setuid32, 105, 0)                                                                       \
    SAME(214, setgid32, 106, 0)                                                                       \
    SAME(215, setfsuid32, 122, 0)                                                                     \
    SAME(216, setfsgid32, 123, 0)                                                                     \
    SAME(220, getdents64, 217, S(0))                                                                  \
    SAME(217, pivot_root, 155, 0)                                                                     \
    SAME(218, mincore, 27, 0)                                                                         \
    SAME(219, madvise, 28, 0)                                                                         \
    CONV(221, fcntl64, 72)                                                                            \
    SAME(224, gettid, 186, 0)                                                                         \
    CONV(225, readahead, 187)                                                                         \
    SAME(226, setxattr, 188, 0)                                                                       \
    SAME(227, lsetxattr, 189, 0)                                                                      \
    SAME(228, fsetxattr, 190, S(0))                                                                   \
    SAME(229, getxattr, 191, 0)                                                                       \
    SAME(230, lgetxattr, 192, 0)                                                                      \
    SAME(231, fgetxattr, 193, S(0))                                                                   \
    SAME(232, listxattr, 194, 0)                                                                      \
    SAME(233, llistxattr, 195, 0)                                                                     \
    SAME(234, flistxattr, 196, S(0))                                                                  \
    SAME(235, removexattr, 197, 0)                                                                    \
    SAME(236, lremovexattr, 198, 0)                                                                   \
    SAME(237, fremovexattr, 199, S(0))                                                                \
    SAME(238, tkill, 200, S(0) | S(1))                                                                \
    SAME(239, sendfile64, 40, S(0) | S(1))                                                            \
    CONV(240, futex, 202)                                                                             \
    SAME(241, sched_setaffinity, 203, S(0))                                                           \
    SAME(242, sched_getaffinity, 204, S(0))                                                           \
    CONV(243, set_thread_area, 158)                                                                   \
    CONV(244, get_thread_area, 158)                                                                   \
    CONV(250, fadvise64, 221)                                                                         \
    SAME(252, exit_group, 231, S(0))                                                                  \
    SAME(254, epoll_create, 213, S(0))                                                                \
    SAME(255, epoll_ctl, 233, S(0) | S(2))                                                            \
    SAME(256, epoll_wait, 232, S(0) | S(3))                                                           \
    SAME(258, set_tid_address, 218, 0)                                                                \
    CONV(259, timer_create, 222)                                                                      \
    CONV(260, timer_settime, 223)                                                                     \
    CONV(261, timer_gettime, 224)                                                                     \
    SAME(262, timer_getoverrun, 225, 0)                                                               \
    SAME(263, timer_delete, 226, 0)                                                                   \
    CONV(264, clock_settime, 227)                                                                     \
    CONV(265, clock_gettime, 228)                                                                     \
    CONV(266, clock_getres, 229)                                                                      \
    CONV(267, clock_nanosleep, 230)                                                                   \
    CONV(268, statfs64, 137)                                                                          \
    CONV(269, fstatfs64, 138)                                                                         \
    SAME(270, tgkill, 234, S(0) | S(1) | S(2))                                                        \
    CONV(271, utimes, 235)                                                                            \
    CONV(272, fadvise64_64, 221)                                                                      \
    CONV(284, waitid, 247)                                                                            \
    SAME(289, ioprio_set, 251, 0)                                                                     \
    SAME(290, ioprio_get, 252, 0)                                                                     \
    SAME(291, inotify_init, 253, 0)                                                                   \
    SAME(292, inotify_add_watch, 254, S(0))                                                           \
    SAME(293, inotify_rm_watch, 255, S(0) | S(1))                                                     \
    SAME(295, openat, 257, S(0))                                                                      \
    SAME(296, mkdirat, 258, S(0))                                                                     \
    SAME(297, mknodat, 259, S(0))                                                                     \
    SAME(298, fchownat, 260, S(0))                                                                    \
    CONV(299, futimesat, 261)                                                                         \
    CONV(300, fstatat64, 262)                                                                         \
    SAME(301, unlinkat, 263, S(0))                                                                    \
    SAME(302, renameat, 264, S(0) | S(2))                                                             \
    SAME(303, linkat, 265, S(0) | S(2))                                                               \
    SAME(304, symlinkat, 266, S(1))                                                                   \
    SAME(305, readlinkat, 267, S(0))                                                                  \
    SAME(306, fchmodat, 268, S(0))                                                                    \
    SAME(307, faccessat, 269, S(0))                                                                   \
    CONV(308, pselect6, 270)                                                                          \
    CONV(309, ppoll, 271)                                                                             \
    SAME(310, unshare, 272, 0)                                                                        \
    SAME(311, set_robust_list, 273, 0)                                                                \
    SAME(312, get_robust_list, 274, S(0))                                                             \
    SAME(313, splice, 275, S(0) | S(2))                                                               \
    CONV(314, sync_file_range, 277)                                                                   \
    SAME(315, tee, 276, S(0) | S(1))                                                                  \
    CONV(316, vmsplice, 278)                                                                          \
    SAME(318, getcpu, 309, 0)                                                                         \
    SAME(319, epoll_pwait, 281, S(0) | S(3))                                                          \
    CONV(320, utimensat, 280)                                                                         \
    SAME(321, signalfd, 282, S(0))                                                                    \
    SAME(322, timerfd_create, 283, 0)                                                                 \
    SAME(323, eventfd, 284, 0)                                                                        \
    CONV(324, fallocate, 285)                                                                         \
    CONV(325, timerfd_settime, 286)                                                                   \
    CONV(326, timerfd_gettime, 287)                                                                   \
    SAME(327, signalfd4, 289, S(0))                                                                   \
    SAME(328, eventfd2, 290, 0)                                                                       \
    SAME(329, epoll_create1, 291, 0)                                                                  \
    SAME(330, dup3, 292, S(0) | S(1))                                                                 \
    SAME(331, pipe2, 293, 0)                                                                          \
    SAME(332, inotify_init1, 294, 0)                                                                  \
    CONV(333, preadv, 295)                                                                            \
    CONV(334, pwritev, 296)                                                                           \
    CONV(335, rt_tgsigqueueinfo, 297)                                                                 \
    SAME(336, perf_event_open, 298, S(1) | S(2) | S(3))                                               \
    CONV(337, recvmmsg, 299)                                                                          \
    SAME(340, prlimit64, 302, S(0))                                                                   \
    SAME(344, syncfs, 306, S(0))                                                                      \
    CONV(345, sendmmsg, 307)                                                                          \
    SAME(346, setns, 308, S(0))                                                                       \
    SAME(349, kcmp, 312, S(0) | S(1))                                                                 \
    SAME(351, sched_setattr, 314, S(0))                                                               \
    SAME(352, sched_getattr, 315, S(0))                                                               \
    SAME(353, renameat2, 316, S(0) | S(2))                                                            \
    CONV(354, seccomp, 317)                                                                           \
    SAME(355, getrandom, 318, 0)                                                                      \
    SAME(356, memfd_create, 319, 0)                                                                   \
    CONV(358, execveat, 322)                                                                          \
    SAME(359, socket, 41, 0)                                                                          \
    SAME(360, socketpair, 53, 0)                                                                      \
    SAME(361, bind, 49, S(0))                                                                         \
    SAME(362, connect, 42, S(0))                                                                      \
    SAME(363, listen, 50, S(0) | S(1))                                                                \
    SAME(364, accept4, 288, S(0))                                                                     \
    CONV(365, getsockopt, 55)                                                                         \
    CONV(366, setsockopt, 54)                                                                         \
    SAME(367, getsockname, 51, S(0))                                                                  \
    SAME(368, getpeername, 52, S(0))                                                                  \
    SAME(369, sendto, 44, S(0))                                                                       \
    CONV(370, sendmsg, 46)                                                                            \
    SAME(371, recvfrom, 45, S(0))                                                                     \
    CONV(372, recvmsg, 47)                                                                            \
    SAME(373, shutdown, 48, S(0))                                                                     \
    SAME(375, membarrier, 324, 0)                                                                     \
    SAME(376, mlock2, 325, 0)                                                                         \
    SAME(377, copy_file_range, 326, S(0) | S(2))                                                      \
    SAME(383, statx, 332, S(0))                                                                       \
    SAME(393, semget, 64, S(0) | S(1))                                                                \
    CONV(394, semctl, 66)                                                                             \
    SAME(395, shmget, 29, S(0) | S(2))                                                                \
    CONV(396, shmctl, 31)                                                                             \
    SAME(397, shmat, 30, S(0))                                                                        \
    SAME(398, shmdt, 67, 0)                                                                           \
    SAME(399, msgget, 68, S(0) | S(1))                                                                \
    CONV(400, msgsnd, 69)                                                                             \
    CONV(401, msgrcv, 70)                                                                             \
    CONV(402, msgctl, 71)                                                                             \
    SAME(403, clock_gettime64, 228, 0)                                                                \
    SAME(404, clock_settime64, 227, 0)                                                                \
    SAME(406, clock_getres_time64, 229, 0)                                                            \
    SAME(407, clock_nanosleep_time64, 230, 0)                                                         \
    SAME(408, timer_gettime64, 224, 0)                                                                \
    SAME(409, timer_settime64, 223, 0)                                                                \
    SAME(410, timerfd_gettime64, 287, S(0))                                                           \
    SAME(411, timerfd_settime64, 286, S(0))                                                           \
    SAME(412, utimensat_time64, 280, S(0))                                                            \
    CONV(413, pselect6_time64, 270)                                                                   \
    SAME(414, ppoll_time64, 271, 0)                                                                   \
    SAME(420, semtimedop_time64, 220, S(0))                                                           \
    CONV(417, recvmmsg_time64, 299)                                                                   \
    CONV(422, futex_time64, 202)                                                                      \
    SAME(423, sched_rr_get_interval_time64, 148, S(0))                                                \
    CONV(424, pidfd_send_signal, 424)                                                                 \
    SAME(425, io_uring_setup, 425, 0)                                                                 \
    SAME(434, pidfd_open, 434, S(0))                                                                  \
    SAME(435, clone3, 435, 0)                                                                         \
    SAME(436, close_range, 436, 0)                                                                    \
    SAME(437, openat2, 437, S(0))                                                                     \
    SAME(438, pidfd_getfd, 438, S(0) | S(1))                                                          \
    SAME(439, faccessat2, 439, S(0))                                                                  \
    CONV(30, utime, 132)                                                                              \
    CONV(82, select, 23)                                                                              \
    CONV(347, process_vm_readv, 310)                                                                  \
    CONV(348, process_vm_writev, 311)                                                                 \
    CONV(378, preadv2, 327)                                                                           \
    CONV(379, pwritev2, 328)                                                                          \
    CONV(384, arch_prctl, 158)                                                                        \
    SAME(386, rseq, 334, 0)                                                                           \
    CONV(421, rt_sigtimedwait_time64, 128)                                                            \
    SAME(441, epoll_pwait2, 441, S(0))                                                                \
    SAME(452, fchmodat2, 452, S(0)) \
    SAME(123, modify_ldt, 154, S(0))

enum { IA32_NUMBERS = 467 };

typedef struct {
    uint16_t x86;    // the x86-64 call, plus one (0: IA-32's number is not dispatched)
    uint8_t convert; // a converter answers it
    uint8_t sign;    // the arguments sign-extended
} Ia32Entry;

#define IA32_SAME(nr, name, x86, mask) [nr] = {(uint16_t)((x86) + 1), 0, (uint8_t)(mask)},
#define IA32_CONV(nr, name, x86) [nr] = {(uint16_t)((x86) + 1), 1, 0},
static const Ia32Entry ia32_table[IA32_NUMBERS] = {IA32_CALLS(IA32_SAME, IA32_CONV)};
#undef IA32_SAME
#undef IA32_CONV

#define IA32_NAME_SAME(nr, name, x86, mask) [nr] = #name,
#define IA32_NAME_CONV(nr, name, x86) [nr] = #name,
static const char *const ia32_names[IA32_NUMBERS] = {IA32_CALLS(IA32_NAME_SAME, IA32_NAME_CONV)};
#undef IA32_NAME_SAME
#undef IA32_NAME_CONV

const char *kernel_ia32_syscall_name(uint64_t number) { return number < IA32_NUMBERS ? ia32_names[number] : NULL; }

uint64_t kernel_ia32_x86_number(uint64_t number) {
    return number < IA32_NUMBERS && ia32_table[number].x86 ? (uint64_t)ia32_table[number].x86 - 1 : UINT64_MAX;
}

static GuestSyscallResult convert(Ia32 *c, uint64_t number) {
    const uint64_t *a = c->a;
    switch (number) {
    case 7: return wait4_ia32(c, a[0], a[1], a[2], 0);
    case 11: return execve_ia32(c, 0);
    case 13: return time_ia32(c);
    case 106: return with_stat(c, 4, (const uint64_t[6]){a[0], a[1]}, 1, 1);
    case 107: return with_stat(c, 6, (const uint64_t[6]){a[0], a[1]}, 1, 1);
    case 108: return with_stat(c, 5, (const uint64_t[6]){sx(a[0]), a[1]}, 1, 1);
    case 195: return with_stat(c, 4, (const uint64_t[6]){a[0], a[1]}, 1, 0);
    case 196: return with_stat(c, 6, (const uint64_t[6]){a[0], a[1]}, 1, 0);
    case 197: return with_stat(c, 5, (const uint64_t[6]){sx(a[0]), a[1]}, 1, 0);
    case 300: return with_stat(c, 262, (const uint64_t[6]){sx(a[0]), a[1], a[2], a[3]}, 2, 0);
    // lseek: a signed 32-bit offset. A position that does not fit in the result is cut to it, as an
    // x86-64 kernel's: Linux's ksys_lseek checks it against its own 64-bit off_t.
    case 19: return x86(c, 8, sx(a[0]), sx(a[1]), a[2], 0, 0, 0);
    case 140: { // _llseek(fd, high, low, result, whence)
        GuestSyscallResult r = x86(c, 8, sx(a[0]), join(a[2], a[1]), a[4], 0, 0, 0);
        if (failed(r)) return r;
        int64_t position = r.value;
        return out(c, a[3], &position, sizeof(position)) ? value(-LINUX_EFAULT) : value(0);
    }
    case 43: return times_ia32(c);
    case 55: return fcntl_ia32(c, 0);
    case 221: return fcntl_ia32(c, 1);
    case 67: return sigaction_ia32(c, 1);
    case 174: return sigaction_ia32(c, 0);
    case 72: { // sigsuspend(old mask word): the high word of the mask stays as it is
        uint64_t current = scratch(c, 8);
        if (!current) return value(-LINUX_EFAULT);
        GuestSyscallResult r = x86(c, 14, 0, 0, current, 8, 0, 0);
        if (failed(r)) return r;
        uint64_t mask;
        if (in(c, current, &mask, 8)) return value(-LINUX_EFAULT);
        mask = (mask & ~(uint64_t)0xffffffffu) | (uint32_t)a[2];
        if (out(c, current, &mask, 8)) return value(-LINUX_EFAULT);
        return x86(c, 130, current, 8, 0, 0, 0, 0);
    }
    case 73: { // sigpending(old word)
        uint64_t wide = scratch(c, 8);
        if (!wide) return value(-LINUX_EFAULT);
        GuestSyscallResult r = x86(c, 127, wide, 8, 0, 0, 0, 0);
        if (failed(r)) return r;
        uint64_t mask;
        if (in(c, wide, &mask, 8)) return value(-LINUX_EFAULT);
        uint32_t narrow = (uint32_t)mask;
        return out(c, a[0], &narrow, sizeof(narrow)) ? value(-LINUX_EFAULT) : r;
    }
    case 126: return sigprocmask_old(c);
    case 75: return setrlimit_ia32(c);
    case 76: case 191: return getrlimit_ia32(c);
    case 77: return getrusage_ia32(c);
    case 78: case 79: { // gettimeofday, settimeofday: a struct timeval, and a struct timezone as it is
        int set = number == 79;
        uint64_t tv = 0;
        if (a[0]) {
            if (set ? timeval_in(c, a[0], &tv, 1) : !(tv = scratch(c, sizeof(Timeval64)))) return value(-LINUX_EFAULT);
        }
        GuestSyscallResult r = x86(c, set ? 164 : 96, tv, a[1], 0, 0, 0, 0);
        if (failed(r) || set || !a[0]) return r;
        return timeval_out(c, tv, a[0], 1) ? value(-LINUX_EFAULT) : r;
    }
    case 90: { // old mmap: its six arguments in an array of words
        uint32_t words[6];
        if (in(c, a[0], words, sizeof(words))) return value(-LINUX_EFAULT);
        if (words[5] & 4095) return value(-LINUX_EINVAL);
        return x86(c, 9, words[0], words[1], words[2], words[3], sx(words[4]), words[5]);
    }
    case 192: return x86(c, 9, a[0], a[1], a[2], a[3], sx(a[4]), a[5] << 12); // mmap2: the offset in pages
    case 92: return x86(c, 76, a[0], sx(a[1]), 0, 0, 0, 0);
    case 93: return x86(c, 77, sx(a[0]), sx(a[1]), 0, 0, 0, 0);
    case 193: return x86(c, 76, a[0], join(a[1], a[2]), 0, 0, 0, 0);
    case 194: return x86(c, 77, sx(a[0]), join(a[1], a[2]), 0, 0, 0, 0);
    case 99: return with_statfs(c, 137, 1);
    case 100: c->a[0] = sx(a[0]); return with_statfs(c, 138, 1);
    case 268: return with_statfs(c, 137, 0);
    case 269: c->a[0] = sx(a[0]); return with_statfs(c, 138, 0);
    case 102: return socketcall_ia32(c);
    case 104: return with_itimerval(c, 38, 1, 2);
    case 105: return with_itimerval(c, 36, -1, 1);
    case 114: return wait4_ia32(c, a[0], a[1], a[2], a[3]);
    case 116: return sysinfo_ia32(c);
    case 117: return ipc_ia32(c);
    case 394: return ipcctl_ia32(c, 's', a[0], a[1], a[2], a[3]);
    case 396: return ipcctl_ia32(c, 'h', a[0], 0, a[1], a[2]);
    case 402: return ipcctl_ia32(c, 'm', a[0], 0, a[1], a[2]);
    case 400: return msgsnd_ia32(c, a[0], a[1], a[2], a[3]);
    case 401: return msgrcv_ia32(c, a[0], a[1], a[2], a[3], a[4]);
    case 119: return value(kernel_sigreturn_legacy(c->task));
    case 173: return value(kernel_sigreturn(c->task));
    case 120: return clone_ia32(c);
    case 141: return getdents_ia32(c);
    case 142: return select_ia32(c, 0, 0);
    case 308: return select_ia32(c, 1, 0);
    case 413: return select_ia32(c, 1, 1);
    case 145: return with_iovec(c, 19, 1, 2, (const uint64_t[6]){sx(a[0]), 0, a[2]});
    case 146: return with_iovec(c, 20, 1, 2, (const uint64_t[6]){sx(a[0]), 0, a[2]});
    case 333: return with_iovec(c, 295, 1, 2, (const uint64_t[6]){sx(a[0]), 0, a[2], join(a[3], a[4]), 0});
    case 334: return with_iovec(c, 296, 1, 2, (const uint64_t[6]){sx(a[0]), 0, a[2], join(a[3], a[4]), 0});
    case 316: return with_iovec(c, 278, 1, 2, (const uint64_t[6]){sx(a[0]), 0, a[2], a[3]});
    case 161: c->a[0] = sx(a[0]); return with_timespec(c, 148, 1, 2, 1);
    case 162: { // nanosleep(request, remain)
        uint64_t request, remain = a[1] ? scratch(c, sizeof(Timespec64)) : 0;
        if (timespec_in(c, a[0], &request) || (a[1] && !remain)) return value(-LINUX_EFAULT);
        GuestSyscallResult r = x86(c, 35, request, remain, 0, 0, 0, 0);
        if (remain && r.value == -LINUX_EINTR && timespec_out(c, remain, a[1])) return value(-LINUX_EFAULT);
        return r;
    }
    case 267: { // clock_nanosleep(clock, flags, request, remain)
        uint64_t request, remain = a[3] ? scratch(c, sizeof(Timespec64)) : 0;
        if (timespec_in(c, a[2], &request) || (a[3] && !remain)) return value(-LINUX_EFAULT);
        GuestSyscallResult r = x86(c, 230, a[0], a[1], request, remain, 0, 0);
        if (remain && r.value == -LINUX_EINTR && timespec_out(c, remain, a[3])) return value(-LINUX_EFAULT);
        return r;
    }
    case 264: return with_timespec(c, 227, 1, 1, 1);
    case 265: return with_timespec(c, 228, 1, 2, 1);
    case 266: return with_timespec(c, 229, 1, 2, 1);
    case 172: return prctl_ia32(c);
    case 177: return sigtimedwait_ia32(c, 0);
    case 178: return with_siginfo_in(c, 129, 2);
    case 335: return with_siginfo_in(c, 297, 3);
    case 424: return with_siginfo_in(c, 424, 2);
    case 180: return x86(c, 17, sx(a[0]), a[1], a[2], join(a[3], a[4]), 0, 0);
    case 181: return x86(c, 18, sx(a[0]), a[1], a[2], join(a[3], a[4]), 0, 0);
    case 225: return x86(c, 187, sx(a[0]), join(a[1], a[2]), a[3], 0, 0, 0);
    case 250: return x86(c, 221, sx(a[0]), join(a[1], a[2]), a[3], sx(a[4]), 0, 0);
    case 272: return x86(c, 221, sx(a[0]), join(a[1], a[2]), join(a[3], a[4]), sx(a[5]), 0, 0);
    case 314: return x86(c, 277, sx(a[0]), join(a[1], a[2]), join(a[3], a[4]), a[5], 0, 0);
    case 324: return x86(c, 285, sx(a[0]), sx(a[1]), join(a[2], a[3]), join(a[4], a[5]), 0, 0);
    case 186: return sigaltstack_ia32(c);
    case 187: { // sendfile(out, in, off_t *offset, count): a 32-bit offset
        uint64_t offset = 0;
        if (a[2]) {
            int32_t narrow;
            if (in(c, a[2], &narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
            int64_t wide = narrow;
            if (!(offset = put(c, &wide, sizeof(wide)))) return value(-LINUX_EFAULT);
        }
        GuestSyscallResult r = x86(c, 40, sx(a[0]), sx(a[1]), offset, a[3], 0, 0);
        if (!offset || r.exited) return r;
        int64_t wide;
        if (in(c, offset, &wide, sizeof(wide))) return value(-LINUX_EFAULT);
        int32_t narrow = (int32_t)wide;
        return out(c, a[2], &narrow, sizeof(narrow)) ? value(-LINUX_EFAULT) : r;
    }
    case 240: return futex_ia32(c, 0);
    case 422: return futex_ia32(c, 1);
    case 243: return thread_area_ia32(c, 1);
    case 244: return thread_area_ia32(c, 0);
    case 259: return timer_create_ia32(c);
    case 260: return with_itimerspec(c, 223, 2, 3);
    case 261: return with_itimerspec(c, 224, -1, 1);
    case 325: c->a[0] = sx(a[0]); return with_itimerspec(c, 286, 2, 3);
    case 326: c->a[0] = sx(a[0]); return with_itimerspec(c, 287, -1, 1);
    case 271: { // utimes(path, struct timeval[2])
        uint64_t times;
        if (timeval_in(c, a[1], &times, 2)) return value(-LINUX_EFAULT);
        return x86(c, 235, a[0], times, 0, 0, 0, 0);
    }
    case 299: { // futimesat(dirfd, path, struct timeval[2])
        uint64_t times;
        if (timeval_in(c, a[2], &times, 2)) return value(-LINUX_EFAULT);
        return x86(c, 261, sx(a[0]), a[1], times, 0, 0, 0);
    }
    case 320: c->a[0] = sx(a[0]); return with_timespec(c, 280, 2, 1, 2);
    case 284: return waitid_ia32(c);
    case 309: { // ppoll(fds, n, struct timespec *, sigset, size)
        uint64_t timeout = 0;
        if (a[2] && timespec_in(c, a[2], &timeout)) return value(-LINUX_EFAULT);
        GuestSyscallResult r = x86(c, 271, a[0], a[1], timeout, a[3], a[4], 0);
        if (timeout && !r.exited && timespec_out(c, timeout, a[2])) return value(-LINUX_EFAULT);
        return r;
    }
    case 337: return mmsg_ia32(c, a[0], a[1], a[2], a[3], a[4], 1, 0);
    case 417: return mmsg_ia32(c, a[0], a[1], a[2], a[3], a[4], 1, 1);
    case 345: return mmsg_ia32(c, a[0], a[1], a[2], a[3], 0, 0, 0);
    case 354: return seccomp_ia32(c);
    case 358: return execve_ia32(c, 1);
    case 365: return getsockopt_ia32(c, a[0], a[1], a[2], a[3], a[4]);
    case 366: return setsockopt_ia32(c, a[0], a[1], a[2], a[3], a[4]);
    case 370: return sendmsg_ia32(c, a[0], a[1], a[2]);
    case 372: return recvmsg_ia32(c, a[0], a[1], a[2]);
    case 30: { // utime(path, struct utimbuf { int32 actime, modtime; })
        uint64_t times = 0;
        if (a[1]) {
            int32_t narrow[2];
            if (in(c, a[1], narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
            int64_t wide[2] = {narrow[0], narrow[1]};
            if (!(times = put(c, wide, sizeof(wide)))) return value(-LINUX_EFAULT);
        }
        return x86(c, 132, a[0], times, 0, 0, 0, 0);
    }
    case 82: { // the old select: its five arguments in an array of words (sel_arg_struct)
        uint32_t words[5];
        if (in(c, a[0], words, sizeof(words))) return value(-LINUX_EFAULT);
        for (int i = 0; i < 5; ++i) c->a[i] = words[i];
        return select_ia32(c, 0, 0);
    }
    case 347: case 348: { // process_vm_readv, process_vm_writev: two iovec arrays
        uint64_t local, remote;
        int error = iovec_in(c, a[1], a[2], &local);
        if (!error) error = iovec_in(c, a[3], a[4], &remote);
        if (error) return value(error);
        return x86(c, number == 347 ? 310 : 311, sx(a[0]), local, a[2], remote, a[4], a[5]);
    }
    case 378: return with_iovec(c, 327, 1, 2, (const uint64_t[6]){sx(a[0]), 0, a[2], join(a[3], a[4]), 0, a[5]});
    case 379: return with_iovec(c, 328, 1, 2, (const uint64_t[6]){sx(a[0]), 0, a[2], join(a[3], a[4]), 0, a[5]});
    case 384: // arch_prctl: an IA-32 program has only do_arch_prctl_common's (CPUID, XSTATE components)
        if (a[0] < 0x1011 || a[0] >= 0x2000) return value(-LINUX_EINVAL);
        return x86(c, 158, a[0], a[1], 0, 0, 0, 0);
    case 421: return sigtimedwait_ia32(c, 1);
    default: return value(-LINUX_ENOSYS);
    }
}

GuestSyscallResult kernel_ia32_dispatch(KernelTask *task, const GuestSyscall *call) {
    uint64_t number = call->number;
    if (number >= IA32_NUMBERS || !ia32_table[number].x86) return value(-LINUX_ENOSYS);
    const Ia32Entry *entry = &ia32_table[number];
    Ia32 c = {.task = task, .call = call, .memory = task->process->memory};
    for (int i = 0; i < 6; ++i)
        c.a[i] = entry->sign >> i & 1 ? sx(call->args[i]) : (uint32_t)call->args[i];
    task->compat_call = 1;
    GuestSyscallResult result = entry->convert ? convert(&c, number)
                                               : x86(&c, entry->x86 - 1u, c.a[0], c.a[1], c.a[2], c.a[3], c.a[4], c.a[5]);
    task->compat_call = 0;
    return result;
}
