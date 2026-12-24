// AArch32's system calls, as arm64's CONFIG_COMPAT answers them on an AArch64 CPU
// (refactor/58-aarch32.md): the svc #0 of a 32-bit ARM EABI process, its number in r7 as ARM's
// table has it (arch/arm/tools/syscall.tbl; arch/arm64/include/asm/unistd32.h), its arguments in
// r0..r5, and the private calls from 0x0f0000 (arch/arm/include/uapi/asm/unistd.h,
// arch/arm64/kernel/sys_compat.c).
//
// Each number is the AArch64 call it is in arm64's compat table (asm-generic's numbering), never
// x86-64's: open's flags, struct epoll_event and the rest are AArch64's as they are ARM's. Most
// are that call itself (SAME), with the arguments zero-extended and the ints it takes
// sign-extended, as Linux's native handler truncates them; where arm64 has a compat_sys_ handler
// a converter answers it (CONV): those every 32-bit ABI shares are core/syscall_compat.c's, and
// here are ARM's own: the calls asm-generic left out that ARM keeps (open, pipe, poll, fork...,
// made of the *at calls and their kin as Linux's own implementations are), ARM's struct stat64,
// the calls arm64 gives an argument order of their own (arch/arm64/kernel/sys32.c:
// arm_fadvise64_64, sync_file_range2, the statfs64 size), and the private calls cacheflush and
// set_tls. 64-bit arguments lie in even register pairs (CompatAbi.pair_aligned). There is no
// socketcall or ipc multiplexer in the EABI: each socket and IPC call has its number. Nothing here
// knows a host.

#include "syscall_aarch32.h"

#include "guest.h"
#include "linux_errno.h"
#include "core/host.h"
#include "core/task/exec_hooks.h"
#include "core/task/task.h"

#include <stddef.h>
#include <string.h>

static GuestSyscallResult value(int64_t v) { return compat_value(v); }
static int failed(GuestSyscallResult r) { return compat_failed(r); }
static uint64_t sx(uint64_t v) { return compat_sx(v); }

// The AArch64 calls ARM's own converters make (include/uapi/asm-generic/unistd.h).
enum {
    A64_EVENTFD2 = 19, A64_EPOLL_CREATE1 = 20, A64_EPOLL_PWAIT = 22, A64_DUP3 = 24, A64_FCNTL = 25,
    A64_INOTIFY_INIT1 = 26, A64_MKNODAT = 33, A64_MKDIRAT = 34, A64_UNLINKAT = 35, A64_SYMLINKAT = 36,
    A64_LINKAT = 37, A64_RENAMEAT = 38, A64_FADVISE64 = 223, A64_FACCESSAT = 48, A64_FCHMODAT = 53,
    A64_FCHOWNAT = 54, A64_OPENAT = 56, A64_PIPE2 = 59, A64_PPOLL = 73, A64_SIGNALFD4 = 74,
    A64_READLINKAT = 78, A64_SYNC_FILE_RANGE = 84, A64_RT_SIGSUSPEND = 133, A64_RT_SIGPROCMASK = 135,
    A64_SETPRIORITY = 140, A64_GETPRIORITY = 141, A64_GETPGID = 155, A64_SENDTO = 206, A64_RECVFROM = 207,
    A64_CLONE = 220, A64_MSYNC = 227, A64_SET_TID_ADDRESS = 96,
};

// The AArch64 call `number`.
static GuestSyscallResult a64(CompatCall *c, uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
    return compat_native(c, number, a0, a1, a2, a3, a4, a5);
}

enum {
    ARM_O_WRONLY = 01, ARM_O_CREAT = 0100, ARM_O_TRUNC = 01000, // ARM's are asm-generic's (arch/arm/include/uapi/asm/fcntl.h)
    ARM_AT_SYMLINK_NOFOLLOW = 0x100, ARM_AT_REMOVEDIR = 0x200,
    ARM_SIGCHLD = 17, ARM_CLONE_VM = 0x100, ARM_CLONE_VFORK = 0x4000,
};
static const uint64_t FDCWD = (uint64_t)(int64_t)-100; // AT_FDCWD

// ---- Files --------------------------------------------------------------------------------------

// ARM's struct stat64 (arch/arm/include/uapi/asm/stat.h): glibc 2.1's, 104 bytes, its long longs
// 8-aligned as the EABI aligns them (arm64's struct stat64 in arch/arm64/include/asm/stat.h is
// this one, which cp_new_stat64 fills; IA-32's is packed, 96 bytes).
typedef struct {
    uint64_t dev;      // 0
    uint32_t pad0;     // 4 bytes, zeroed
    uint32_t ino32;    // 12: __st_ino, the low word of st_ino
    uint32_t mode;     // 16
    uint32_t nlink;    // 20
    uint32_t uid, gid; // 24, 28
    uint64_t rdev;     // 32
    uint32_t pad3;     // 40, then 4 bytes the EABI's alignment leaves (zeroed)
    int64_t size;      // 48
    uint32_t blksize;  // 56, then 4 bytes
    uint64_t blocks;   // 64
    uint32_t atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec; // 72 .. 92
    uint64_t ino;      // 96
} Stat64;
_Static_assert(sizeof(Stat64) == 104 && offsetof(Stat64, ino32) == 12 && offsetof(Stat64, rdev) == 32 &&
                   offsetof(Stat64, size) == 48 && offsetof(Stat64, blksize) == 56 && offsetof(Stat64, blocks) == 64 &&
                   offsetof(Stat64, atime) == 72 && offsetof(Stat64, ino) == 96,
               "ARM's struct stat64");

static size_t stat64_encode(const CompatStat *s, unsigned char out[128]) {
    Stat64 t;
    memset(&t, 0, sizeof(t)); // the padding too, as Linux's cp_new_stat64 clears it
    t.dev = s->dev;
    t.ino32 = (uint32_t)s->ino;
    t.mode = s->mode;
    t.nlink = (uint32_t)s->nlink;
    t.uid = s->uid;
    t.gid = s->gid;
    t.rdev = s->rdev;
    t.size = s->size;
    t.blksize = (uint32_t)s->blksize;
    t.blocks = (uint64_t)s->blocks;
    t.atime = (uint32_t)s->atime;
    t.atime_nsec = (uint32_t)s->atime_nsec;
    t.mtime = (uint32_t)s->mtime;
    t.mtime_nsec = (uint32_t)s->mtime_nsec;
    t.ctime = (uint32_t)s->ctime;
    t.ctime_nsec = (uint32_t)s->ctime_nsec;
    t.ino = s->ino;
    memcpy(out, &t, sizeof(t));
    return sizeof(t);
}

// The path calls asm-generic has only as *at calls (fs/namei.c, fs/open.c make each of the other).
static GuestSyscallResult arm_open(CompatCall *c) { return a64(c, A64_OPENAT, FDCWD, c->a[0], c->a[1], c->a[2], 0, 0); }
static GuestSyscallResult arm_creat(CompatCall *c) {
    return a64(c, A64_OPENAT, FDCWD, c->a[0], ARM_O_CREAT | ARM_O_WRONLY | ARM_O_TRUNC, c->a[1], 0, 0);
}
static GuestSyscallResult arm_link(CompatCall *c) { return a64(c, A64_LINKAT, FDCWD, c->a[0], FDCWD, c->a[1], 0, 0); }
static GuestSyscallResult arm_unlink(CompatCall *c) { return a64(c, A64_UNLINKAT, FDCWD, c->a[0], 0, 0, 0, 0); }
static GuestSyscallResult arm_rmdir(CompatCall *c) { return a64(c, A64_UNLINKAT, FDCWD, c->a[0], ARM_AT_REMOVEDIR, 0, 0, 0); }
static GuestSyscallResult arm_mknod(CompatCall *c) { return a64(c, A64_MKNODAT, FDCWD, c->a[0], c->a[1], c->a[2], 0, 0); }
static GuestSyscallResult arm_mkdir(CompatCall *c) { return a64(c, A64_MKDIRAT, FDCWD, c->a[0], c->a[1], 0, 0, 0); }
static GuestSyscallResult arm_chmod(CompatCall *c) { return a64(c, A64_FCHMODAT, FDCWD, c->a[0], c->a[1], 0, 0, 0); }
static GuestSyscallResult arm_access(CompatCall *c) { return a64(c, A64_FACCESSAT, FDCWD, c->a[0], c->a[1], 0, 0, 0); }
static GuestSyscallResult arm_rename(CompatCall *c) { return a64(c, A64_RENAMEAT, FDCWD, c->a[0], FDCWD, c->a[1], 0, 0); }
static GuestSyscallResult arm_symlink(CompatCall *c) { return a64(c, A64_SYMLINKAT, c->a[0], FDCWD, c->a[1], 0, 0, 0); }
static GuestSyscallResult arm_readlink(CompatCall *c) {
    return a64(c, A64_READLINKAT, FDCWD, c->a[0], c->a[1], sx(c->a[2]), 0, 0);
}
static GuestSyscallResult arm_chown32(CompatCall *c) {
    return a64(c, A64_FCHOWNAT, FDCWD, c->a[0], c->a[1], c->a[2], 0, 0);
}
static GuestSyscallResult arm_lchown32(CompatCall *c) {
    return a64(c, A64_FCHOWNAT, FDCWD, c->a[0], c->a[1], c->a[2], ARM_AT_SYMLINK_NOFOLLOW, 0);
}

// dup2: dup3, but the same descriptor twice is that descriptor if it is open (ksys_dup2).
static GuestSyscallResult arm_dup2(CompatCall *c) {
    uint64_t from = sx(c->a[0]), to = sx(c->a[1]);
    if (from != to) return a64(c, A64_DUP3, from, to, 0, 0, 0, 0);
    GuestSyscallResult r = a64(c, A64_FCNTL, from, 1 /* F_GETFD */, 0, 0, 0, 0);
    return failed(r) ? r : value((int64_t)(int32_t)from);
}

static GuestSyscallResult arm_pipe(CompatCall *c) { return a64(c, A64_PIPE2, c->a[0], 0, 0, 0, 0, 0); }

// statfs64 and fstatfs64(path or fd, size, buffer): arm64's aarch32_statfs64 takes 88, the size
// the EABI's struct statfs64 had before it was packed, as 84 (arch/arm64/kernel/sys32.c).
static GuestSyscallResult arm_statfs64(CompatCall *c) {
    if (c->a[1] == 88) c->a[1] = 84;
    return compat_sys_statfs64(c);
}
static GuestSyscallResult arm_fstatfs64(CompatCall *c) {
    if (c->a[1] == 88) c->a[1] = 84;
    return compat_sys_fstatfs64(c);
}

// arm_fadvise64_64(fd, advice, offset, len): ARM's order, so that the 64-bit arguments take the
// pairs r2/r3 and r4/r5 (arch/arm64/kernel/sys32.c, aarch32_fadvise64_64).
static GuestSyscallResult arm_fadvise64_64(CompatCall *c) {
    int slot = 2;
    uint64_t offset = compat_arg64(c, &slot);
    uint64_t length = compat_arg64(c, &slot);
    return a64(c, A64_FADVISE64, sx(c->a[0]), offset, length, sx(c->a[1]), 0, 0);
}

// sync_file_range2(fd, flags, offset, nbytes): the same for sync_file_range (aarch32_sync_file_range2).
static GuestSyscallResult arm_sync_file_range2(CompatCall *c) {
    int slot = 2;
    uint64_t offset = compat_arg64(c, &slot);
    uint64_t nbytes = compat_arg64(c, &slot);
    return a64(c, A64_SYNC_FILE_RANGE, sx(c->a[0]), offset, nbytes, c->a[1], 0, 0);
}

// ---- Events --------------------------------------------------------------------------------------

// poll(fds, nfds, timeout in ms): ppoll with the time as a timespec, none for a negative one
// (fs/select.c, sys_poll).
static GuestSyscallResult arm_poll(CompatCall *c) {
    int32_t ms = (int32_t)c->a[2];
    uint64_t timeout = 0;
    if (ms >= 0) {
        int64_t ts[2] = {ms / 1000, (int64_t)(ms % 1000) * 1000000};
        if (!(timeout = compat_put(c, ts, sizeof(ts)))) return value(-LINUX_EFAULT);
    }
    return a64(c, A64_PPOLL, c->a[0], c->a[1], timeout, 0, 0, 0);
}

static GuestSyscallResult arm_epoll_create(CompatCall *c) { // epoll_create(size): size > 0
    if ((int32_t)c->a[0] <= 0) return value(-LINUX_EINVAL);
    return a64(c, A64_EPOLL_CREATE1, 0, 0, 0, 0, 0, 0);
}
// epoll_wait(epfd, events, maxevents, timeout): ARM's EABI struct epoll_event is AArch64's (16 bytes,
// the u64 8-aligned; only x86-64 packs it).
static GuestSyscallResult arm_epoll_wait(CompatCall *c) {
    return a64(c, A64_EPOLL_PWAIT, sx(c->a[0]), c->a[1], sx(c->a[2]), sx(c->a[3]), 0, 8);
}
static GuestSyscallResult arm_signalfd(CompatCall *c) {
    return a64(c, A64_SIGNALFD4, sx(c->a[0]), c->a[1], c->a[2], 0, 0, 0);
}
static GuestSyscallResult arm_eventfd(CompatCall *c) { return a64(c, A64_EVENTFD2, c->a[0], 0, 0, 0, 0, 0); }
static GuestSyscallResult arm_inotify_init(CompatCall *c) { return a64(c, A64_INOTIFY_INIT1, 0, 0, 0, 0, 0, 0); }

// ---- Processes and signals ------------------------------------------------------------------------

static GuestSyscallResult arm_fork(CompatCall *c) { return a64(c, A64_CLONE, ARM_SIGCHLD, 0, 0, 0, 0, 0); }
static GuestSyscallResult arm_vfork(CompatCall *c) {
    return a64(c, A64_CLONE, ARM_CLONE_VM | ARM_CLONE_VFORK | ARM_SIGCHLD, 0, 0, 0, 0, 0);
}
static GuestSyscallResult arm_getpgrp(CompatCall *c) { return a64(c, A64_GETPGID, 0, 0, 0, 0, 0, 0); }

// pause: rt_sigsuspend with the mask the thread has (kernel/signal.c, sys_pause sleeps as that does).
static GuestSyscallResult arm_pause(CompatCall *c) {
    uint64_t mask = compat_scratch(c, 8);
    if (!mask) return value(-LINUX_EFAULT);
    GuestSyscallResult r = a64(c, A64_RT_SIGPROCMASK, 0, 0, mask, 8, 0, 0);
    if (failed(r)) return r;
    return a64(c, A64_RT_SIGSUSPEND, mask, 8, 0, 0, 0, 0);
}

// nice(increment): the nice value moved by the increment, kept in [-20, 19] (kernel/sched/syscalls.c);
// getpriority answers 20 - nice. Lowering it without the right is EPERM, where setpriority says EACCES.
static GuestSyscallResult arm_nice(CompatCall *c) {
    int32_t increment = (int32_t)c->a[0];
    if (increment < -40) increment = -40;
    if (increment > 40) increment = 40;
    GuestSyscallResult r = a64(c, A64_GETPRIORITY, 0, 0, 0, 0, 0, 0);
    if (failed(r)) return r;
    int64_t nice = 20 - r.value + increment;
    if (nice < -20) nice = -20;
    if (nice > 19) nice = 19;
    r = a64(c, A64_SETPRIORITY, 0, 0, (uint64_t)nice, 0, 0, 0);
    if (!r.exited && r.value == -LINUX_EACCES) return value(-LINUX_EPERM);
    return r;
}

// ---- Sockets --------------------------------------------------------------------------------------

static GuestSyscallResult arm_send(CompatCall *c) { // send(fd, buf, len, flags)
    return a64(c, A64_SENDTO, sx(c->a[0]), c->a[1], c->a[2], c->a[3], 0, 0);
}
static GuestSyscallResult arm_recv(CompatCall *c) { // recv(fd, buf, len, flags)
    return a64(c, A64_RECVFROM, sx(c->a[0]), c->a[1], c->a[2], c->a[3], 0, 0);
}

// ---- The private calls (0x0f0000 on) ---------------------------------------------------------------

// cacheflush(start, end, flags): the guest wrote code in [start, end) and asks that it run
// (arch/arm64/kernel/sys_compat.c, __do_compat_cache_op). EINVAL for an empty-backwards range or
// any flag; EFAULT where a byte of it is not mapped readable, where the cache operation would fault.
// The translations of the range are dropped (exec_code_sync: the IR's code sync, ir_code_sync_note,
// in a worker that has one; refactor/58-aarch32.md section 4).
static GuestSyscallResult arm_cacheflush(CompatCall *c) {
    uint64_t start = c->a[0], end = c->a[1];
    if (end < start || c->a[2]) return value(-LINUX_EINVAL);
    if (end == start) return value(0);
    uint64_t covered = 0;
    for (const GuestRegion *p = guest_region_overlapping(c->memory, start, end, NULL); p;
         p = guest_region_overlapping(c->memory, start, end, p)) {
        if (!(p->permissions & GUEST_READ)) return value(-LINUX_EFAULT);
        uint64_t low = p->start.value, high = low + p->size;
        covered += (high < end ? high : end) - (low > start ? low : start);
    }
    if (covered != end - start) return value(-LINUX_EFAULT);
    exec_code_sync(c->memory, start, (size_t)(end - start));
    return value(0);
}

// set_tls(value): the thread's TPIDRRO_EL0, AArch32's TPIDRURO, which it reads with
// mrc p15, 0, Rt, c13, c0, 3 (arm64's compat_arm_syscall). The worker keeps it
// (HostTask.thread_bases); without it, ENOSYS.
static GuestSyscallResult arm_set_tls(CompatCall *c) {
    const Host *host = c->task->process->host;
    if (!host || !host->task || !host->task->thread_bases) return value(-LINUX_ENOSYS);
    uint64_t bases[2] = {(uint32_t)c->a[0], 0};
    host->task->thread_bases(c->task, 1, bases);
    return value(0);
}

// ARM's private calls (arch/arm/include/uapi/asm/unistd.h, __ARM_NR_BASE 0x0f0000). arm64 answers
// cacheflush and set_tls; breakpoint, usr26, usr32 and get_tls are ENOSYS there, as is every number
// below 0x0f0800 (__ARM_NR_COMPAT_END). Above it arm64 raises SIGILL: here those are ENOSYS too
// (refactor/58-aarch32.md section 4: not done).
enum { ARM_NR_BASE = 0x0f0000, ARM_NR_CACHEFLUSH = ARM_NR_BASE + 2, ARM_NR_SET_TLS = ARM_NR_BASE + 5 };

// The lock class each takes is that of the AArch64 call it is like: msync's, which reads the
// regions; set_tid_address's.
static const CompatEntry arm_cacheflush_entry = {A64_MSYNC + 1, 0, arm_cacheflush};
static const CompatEntry arm_set_tls_entry = {A64_SET_TID_ADDRESS + 1, 0, arm_set_tls};

static const CompatEntry *arm_private(uint64_t number, const char **name) {
    const CompatEntry *entry = NULL;
    const char *called = NULL;
    switch (number) {
    case ARM_NR_CACHEFLUSH: entry = &arm_cacheflush_entry, called = "cacheflush"; break;
    case ARM_NR_SET_TLS: entry = &arm_set_tls_entry, called = "set_tls"; break;
    default: break;
    }
    if (entry && name) *name = called;
    return entry;
}

// ---- The table --------------------------------------------------------------------------------------

#define S(i) (1u << (i))
// SAME(nr, name, a64, signed): ARM's call `nr` is AArch64's `a64`, its arguments zero-extended but
// those in `signed`. CONV(nr, name, a64, convert): a converter makes it, under the lock class of
// AArch64's `a64`. The numbers ARM has and these leave out are ENOSYS (refactor/58-aarch32.md
// section 4): the 16-bit uid calls, the mq_* calls, and those AArch64's table has not either.
#define ARM32_CALLS(SAME, CONV)                                                                          \
    SAME(1, exit, 93, S(0))                                                                             \
    CONV(2, fork, 220, arm_fork)                                                                        \
    SAME(3, read, 63, S(0))                                                                             \
    SAME(4, write, 64, S(0))                                                                            \
    CONV(5, open, 56, arm_open)                                                                         \
    SAME(6, close, 57, S(0))                                                                            \
    CONV(8, creat, 56, arm_creat)                                                                       \
    CONV(9, link, 37, arm_link)                                                                         \
    CONV(10, unlink, 35, arm_unlink)                                                                    \
    CONV(11, execve, 221, compat_sys_execve)                                                            \
    SAME(12, chdir, 49, 0)                                                                              \
    CONV(14, mknod, 33, arm_mknod)                                                                      \
    CONV(15, chmod, 53, arm_chmod)                                                                      \
    CONV(19, lseek, 62, compat_sys_lseek)                                                               \
    SAME(20, getpid, 172, 0)                                                                            \
    SAME(21, mount, 40, 0)                                                                              \
    SAME(26, ptrace, 117, S(0) | S(1))                                                                  \
    CONV(29, pause, 133, arm_pause)                                                                     \
    CONV(33, access, 48, arm_access)                                                                    \
    CONV(34, nice, 140, arm_nice)                                                                       \
    SAME(36, sync, 81, 0)                                                                               \
    SAME(37, kill, 129, S(0) | S(1))                                                                    \
    CONV(38, rename, 38, arm_rename)                                                                    \
    CONV(39, mkdir, 34, arm_mkdir)                                                                      \
    CONV(40, rmdir, 35, arm_rmdir)                                                                      \
    SAME(41, dup, 23, S(0))                                                                             \
    CONV(42, pipe, 59, arm_pipe)                                                                        \
    CONV(43, times, 153, compat_sys_times)                                                              \
    SAME(45, brk, 214, 0)                                                                               \
    SAME(51, acct, 89, 0)                                                                               \
    SAME(52, umount2, 39, 0)                                                                            \
    SAME(54, ioctl, 29, S(0))                                                                           \
    CONV(55, fcntl, 25, compat_sys_fcntl)                                                               \
    SAME(57, setpgid, 154, S(0) | S(1))                                                                 \
    SAME(60, umask, 166, 0)                                                                             \
    SAME(61, chroot, 51, 0)                                                                             \
    CONV(63, dup2, 24, arm_dup2)                                                                        \
    SAME(64, getppid, 173, 0)                                                                           \
    CONV(65, getpgrp, 155, arm_getpgrp)                                                                 \
    SAME(66, setsid, 157, 0)                                                                            \
    CONV(67, sigaction, 134, compat_sys_sigaction)                                                      \
    CONV(72, sigsuspend, 133, compat_sys_sigsuspend)                                                    \
    CONV(73, sigpending, 136, compat_sys_sigpending)                                                    \
    SAME(74, sethostname, 161, 0)                                                                       \
    CONV(75, setrlimit, 164, compat_sys_setrlimit)                                                      \
    CONV(77, getrusage, 165, compat_sys_getrusage)                                                      \
    CONV(78, gettimeofday, 169, compat_sys_gettimeofday)                                                \
    CONV(79, settimeofday, 170, compat_sys_settimeofday)                                                \
    CONV(83, symlink, 36, arm_symlink)                                                                  \
    CONV(85, readlink, 78, arm_readlink)                                                                \
    SAME(87, swapon, 224, 0)                                                                            \
    SAME(88, reboot, 142, S(0) | S(1))                                                                  \
    SAME(91, munmap, 215, 0)                                                                            \
    CONV(92, truncate, 45, compat_sys_truncate)                                                         \
    CONV(93, ftruncate, 46, compat_sys_ftruncate)                                                       \
    SAME(94, fchmod, 52, S(0))                                                                          \
    SAME(96, getpriority, 141, S(1))                                                                    \
    SAME(97, setpriority, 140, S(1) | S(2))                                                             \
    CONV(99, statfs, 43, compat_sys_statfs)                                                             \
    CONV(100, fstatfs, 44, compat_sys_fstatfs)                                                          \
    SAME(103, syslog, 116, 0)                                                                           \
    CONV(104, setitimer, 103, compat_sys_setitimer)                                                     \
    CONV(105, getitimer, 102, compat_sys_getitimer)                                                     \
    CONV(106, stat, 79, compat_sys_newstat)                                                             \
    CONV(107, lstat, 79, compat_sys_newlstat)                                                           \
    CONV(108, fstat, 80, compat_sys_newfstat)                                                           \
    SAME(111, vhangup, 58, 0)                                                                           \
    CONV(114, wait4, 260, compat_sys_wait4)                                                             \
    SAME(115, swapoff, 225, 0)                                                                          \
    CONV(116, sysinfo, 179, compat_sys_sysinfo)                                                         \
    SAME(118, fsync, 82, S(0))                                                                          \
    CONV(119, sigreturn, 139, compat_sys_sigreturn)                                                     \
    SAME(120, clone, 220, 0)                                                                            \
    SAME(121, setdomainname, 162, 0)                                                                    \
    SAME(122, uname, 160, 0)                                                                            \
    SAME(125, mprotect, 226, 0)                                                                         \
    CONV(126, sigprocmask, 135, compat_sys_sigprocmask)                                                 \
    SAME(132, getpgid, 155, S(0))                                                                       \
    SAME(133, fchdir, 50, S(0))                                                                         \
    SAME(136, personality, 92, 0)                                                                       \
    CONV(140, _llseek, 62, compat_sys_llseek)                                                           \
    CONV(141, getdents, 61, compat_sys_getdents)                                                        \
    CONV(142, _newselect, 72, compat_sys_newselect)                                                     \
    SAME(143, flock, 32, S(0))                                                                          \
    SAME(144, msync, 227, 0)                                                                            \
    CONV(145, readv, 65, compat_sys_readv)                                                              \
    CONV(146, writev, 66, compat_sys_writev)                                                            \
    SAME(147, getsid, 156, S(0))                                                                        \
    SAME(148, fdatasync, 83, S(0))                                                                      \
    SAME(150, mlock, 228, 0)                                                                            \
    SAME(151, munlock, 229, 0)                                                                          \
    SAME(152, mlockall, 230, 0)                                                                         \
    SAME(153, munlockall, 231, 0)                                                                       \
    SAME(154, sched_setparam, 118, S(0))                                                                \
    SAME(155, sched_getparam, 121, S(0))                                                                \
    SAME(156, sched_setscheduler, 119, S(0) | S(1))                                                     \
    SAME(157, sched_getscheduler, 120, S(0))                                                            \
    SAME(158, sched_yield, 124, 0)                                                                      \
    SAME(159, sched_get_priority_max, 125, S(0))                                                        \
    SAME(160, sched_get_priority_min, 126, S(0))                                                        \
    CONV(161, sched_rr_get_interval, 127, compat_sys_sched_rr_get_interval)                             \
    CONV(162, nanosleep, 101, compat_sys_nanosleep)                                                     \
    SAME(163, mremap, 216, 0)                                                                           \
    CONV(168, poll, 73, arm_poll)                                                                       \
    CONV(172, prctl, 167, compat_sys_prctl)                                                             \
    CONV(173, rt_sigreturn, 139, compat_sys_rt_sigreturn)                                               \
    CONV(174, rt_sigaction, 134, compat_sys_rt_sigaction)                                               \
    SAME(175, rt_sigprocmask, 135, S(0))                                                                \
    SAME(176, rt_sigpending, 136, 0)                                                                    \
    CONV(177, rt_sigtimedwait, 137, compat_sys_rt_sigtimedwait)                                         \
    CONV(178, rt_sigqueueinfo, 138, compat_sys_rt_sigqueueinfo)                                         \
    SAME(179, rt_sigsuspend, 133, 0)                                                                    \
    CONV(180, pread64, 67, compat_sys_pread64)                                                          \
    CONV(181, pwrite64, 68, compat_sys_pwrite64)                                                        \
    SAME(183, getcwd, 17, 0)                                                                            \
    SAME(184, capget, 90, 0)                                                                            \
    SAME(185, capset, 91, 0)                                                                            \
    CONV(186, sigaltstack, 132, compat_sys_sigaltstack)                                                 \
    CONV(187, sendfile, 71, compat_sys_sendfile)                                                        \
    CONV(190, vfork, 220, arm_vfork)                                                                    \
    CONV(191, ugetrlimit, 163, compat_sys_getrlimit)                                                    \
    CONV(192, mmap2, 222, compat_sys_mmap2)                                                             \
    CONV(193, truncate64, 45, compat_sys_truncate64)                                                    \
    CONV(194, ftruncate64, 46, compat_sys_ftruncate64)                                                  \
    CONV(195, stat64, 79, compat_sys_stat64)                                                            \
    CONV(196, lstat64, 79, compat_sys_lstat64)                                                          \
    CONV(197, fstat64, 80, compat_sys_fstat64)                                                          \
    CONV(198, lchown32, 54, arm_lchown32)                                                               \
    SAME(199, getuid32, 174, 0)                                                                         \
    SAME(200, getgid32, 176, 0)                                                                         \
    SAME(201, geteuid32, 175, 0)                                                                        \
    SAME(202, getegid32, 177, 0)                                                                        \
    SAME(203, setreuid32, 145, 0)                                                                       \
    SAME(204, setregid32, 143, 0)                                                                       \
    SAME(205, getgroups32, 158, S(0))                                                                   \
    SAME(206, setgroups32, 159, S(0))                                                                   \
    SAME(207, fchown32, 55, S(0))                                                                       \
    SAME(208, setresuid32, 147, 0)                                                                      \
    SAME(209, getresuid32, 148, 0)                                                                      \
    SAME(210, setresgid32, 149, 0)                                                                      \
    SAME(211, getresgid32, 150, 0)                                                                      \
    CONV(212, chown32, 54, arm_chown32)                                                                 \
    SAME(213, setuid32, 146, 0)                                                                         \
    SAME(214, setgid32, 144, 0)                                                                         \
    SAME(215, setfsuid32, 151, 0)                                                                       \
    SAME(216, setfsgid32, 152, 0)                                                                       \
    SAME(217, getdents64, 61, S(0))                                                                     \
    SAME(218, pivot_root, 41, 0)                                                                        \
    SAME(219, mincore, 232, 0)                                                                          \
    SAME(220, madvise, 233, 0)                                                                          \
    CONV(221, fcntl64, 25, compat_sys_fcntl64)                                                          \
    SAME(224, gettid, 178, 0)                                                                           \
    CONV(225, readahead, 213, compat_sys_readahead)                                                     \
    SAME(226, setxattr, 5, 0)                                                                           \
    SAME(227, lsetxattr, 6, 0)                                                                          \
    SAME(228, fsetxattr, 7, S(0))                                                                       \
    SAME(229, getxattr, 8, 0)                                                                           \
    SAME(230, lgetxattr, 9, 0)                                                                          \
    SAME(231, fgetxattr, 10, S(0))                                                                      \
    SAME(232, listxattr, 11, 0)                                                                         \
    SAME(233, llistxattr, 12, 0)                                                                        \
    SAME(234, flistxattr, 13, S(0))                                                                     \
    SAME(235, removexattr, 14, 0)                                                                       \
    SAME(236, lremovexattr, 15, 0)                                                                      \
    SAME(237, fremovexattr, 16, S(0))                                                                   \
    SAME(238, tkill, 130, S(0) | S(1))                                                                  \
    SAME(239, sendfile64, 71, S(0) | S(1))                                                              \
    CONV(240, futex, 98, compat_sys_futex)                                                              \
    SAME(241, sched_setaffinity, 122, S(0))                                                             \
    SAME(242, sched_getaffinity, 123, S(0))                                                             \
    SAME(248, exit_group, 94, S(0))                                                                     \
    CONV(250, epoll_create, 20, arm_epoll_create)                                                       \
    SAME(251, epoll_ctl, 21, S(0) | S(2))                                                               \
    CONV(252, epoll_wait, 22, arm_epoll_wait)                                                           \
    SAME(256, set_tid_address, 96, 0)                                                                   \
    CONV(257, timer_create, 107, compat_sys_timer_create)                                               \
    CONV(258, timer_settime, 110, compat_sys_timer_settime)                                             \
    CONV(259, timer_gettime, 108, compat_sys_timer_gettime)                                             \
    SAME(260, timer_getoverrun, 109, 0)                                                                 \
    SAME(261, timer_delete, 111, 0)                                                                     \
    CONV(262, clock_settime, 112, compat_sys_clock_settime)                                             \
    CONV(263, clock_gettime, 113, compat_sys_clock_gettime)                                             \
    CONV(264, clock_getres, 114, compat_sys_clock_getres)                                               \
    CONV(265, clock_nanosleep, 115, compat_sys_clock_nanosleep)                                         \
    CONV(266, statfs64, 43, arm_statfs64)                                                               \
    CONV(267, fstatfs64, 44, arm_fstatfs64)                                                             \
    SAME(268, tgkill, 131, S(0) | S(1) | S(2))                                                          \
    CONV(269, utimes, 88, compat_sys_utimes)                                                            \
    CONV(270, arm_fadvise64_64, 223, arm_fadvise64_64)                                                  \
    CONV(280, waitid, 95, compat_sys_waitid)                                                            \
    SAME(281, socket, 198, 0)                                                                           \
    SAME(282, bind, 200, S(0))                                                                          \
    SAME(283, connect, 203, S(0))                                                                       \
    SAME(284, listen, 201, S(0) | S(1))                                                                 \
    SAME(285, accept, 202, S(0))                                                                        \
    SAME(286, getsockname, 204, S(0))                                                                   \
    SAME(287, getpeername, 205, S(0))                                                                   \
    SAME(288, socketpair, 199, 0)                                                                       \
    CONV(289, send, 206, arm_send)                                                                      \
    SAME(290, sendto, 206, S(0))                                                                        \
    CONV(291, recv, 207, arm_recv)                                                                      \
    SAME(292, recvfrom, 207, S(0))                                                                      \
    SAME(293, shutdown, 210, S(0))                                                                      \
    CONV(294, setsockopt, 208, compat_sys_setsockopt)                                                   \
    CONV(295, getsockopt, 209, compat_sys_getsockopt)                                                   \
    CONV(296, sendmsg, 211, compat_sys_sendmsg)                                                         \
    CONV(297, recvmsg, 212, compat_sys_recvmsg)                                                         \
    SAME(298, semop, 193, S(0))                                                                         \
    SAME(299, semget, 190, S(0) | S(1))                                                                 \
    CONV(300, semctl, 191, compat_sys_semctl)                                                           \
    CONV(301, msgsnd, 189, compat_sys_msgsnd)                                                           \
    CONV(302, msgrcv, 188, compat_sys_msgrcv)                                                           \
    SAME(303, msgget, 186, S(0) | S(1))                                                                 \
    CONV(304, msgctl, 187, compat_sys_msgctl)                                                           \
    SAME(305, shmat, 196, S(0))                                                                         \
    SAME(306, shmdt, 197, 0)                                                                            \
    SAME(307, shmget, 194, S(0) | S(2))                                                                 \
    CONV(308, shmctl, 195, compat_sys_shmctl)                                                           \
    CONV(312, semtimedop, 192, compat_sys_semtimedop)                                                   \
    SAME(314, ioprio_set, 30, 0)                                                                        \
    SAME(315, ioprio_get, 31, 0)                                                                        \
    CONV(316, inotify_init, 26, arm_inotify_init)                                                       \
    SAME(317, inotify_add_watch, 27, S(0))                                                              \
    SAME(318, inotify_rm_watch, 28, S(0) | S(1))                                                        \
    SAME(322, openat, 56, S(0))                                                                         \
    SAME(323, mkdirat, 34, S(0))                                                                        \
    SAME(324, mknodat, 33, S(0))                                                                        \
    SAME(325, fchownat, 54, S(0))                                                                       \
    CONV(326, futimesat, 88, compat_sys_futimesat)                                                      \
    CONV(327, fstatat64, 79, compat_sys_fstatat64)                                                      \
    SAME(328, unlinkat, 35, S(0))                                                                       \
    SAME(329, renameat, 38, S(0) | S(2))                                                                \
    SAME(330, linkat, 37, S(0) | S(2))                                                                  \
    SAME(331, symlinkat, 36, S(1))                                                                      \
    SAME(332, readlinkat, 78, S(0))                                                                     \
    SAME(333, fchmodat, 53, S(0))                                                                       \
    SAME(334, faccessat, 48, S(0))                                                                      \
    CONV(335, pselect6, 72, compat_sys_pselect6)                                                        \
    CONV(336, ppoll, 73, compat_sys_ppoll)                                                              \
    SAME(337, unshare, 97, 0)                                                                           \
    SAME(338, set_robust_list, 99, 0)                                                                   \
    SAME(339, get_robust_list, 100, S(0))                                                               \
    SAME(340, splice, 76, S(0) | S(2))                                                                  \
    CONV(341, sync_file_range2, 84, arm_sync_file_range2)                                               \
    SAME(342, tee, 77, S(0) | S(1))                                                                     \
    CONV(343, vmsplice, 75, compat_sys_vmsplice)                                                        \
    SAME(345, getcpu, 168, 0)                                                                           \
    SAME(346, epoll_pwait, 22, S(0) | S(3))                                                             \
    CONV(348, utimensat, 88, compat_sys_utimensat)                                                      \
    CONV(349, signalfd, 74, arm_signalfd)                                                               \
    SAME(350, timerfd_create, 85, 0)                                                                    \
    CONV(351, eventfd, 19, arm_eventfd)                                                                 \
    CONV(352, fallocate, 47, compat_sys_fallocate)                                                      \
    CONV(353, timerfd_settime, 86, compat_sys_timerfd_settime)                                          \
    CONV(354, timerfd_gettime, 87, compat_sys_timerfd_gettime)                                          \
    SAME(355, signalfd4, 74, S(0))                                                                      \
    SAME(356, eventfd2, 19, 0)                                                                          \
    SAME(357, epoll_create1, 20, 0)                                                                     \
    SAME(358, dup3, 24, S(0) | S(1))                                                                    \
    SAME(359, pipe2, 59, 0)                                                                             \
    SAME(360, inotify_init1, 26, 0)                                                                     \
    CONV(361, preadv, 69, compat_sys_preadv)                                                            \
    CONV(362, pwritev, 70, compat_sys_pwritev)                                                          \
    CONV(363, rt_tgsigqueueinfo, 240, compat_sys_rt_tgsigqueueinfo)                                     \
    SAME(364, perf_event_open, 241, S(1) | S(2) | S(3))                                                 \
    CONV(365, recvmmsg, 243, compat_sys_recvmmsg)                                                       \
    SAME(366, accept4, 242, S(0))                                                                       \
    SAME(369, prlimit64, 261, S(0))                                                                     \
    SAME(373, syncfs, 267, S(0))                                                                        \
    CONV(374, sendmmsg, 269, compat_sys_sendmmsg)                                                       \
    SAME(375, setns, 268, S(0))                                                                         \
    CONV(376, process_vm_readv, 270, compat_sys_process_vm_readv)                                       \
    CONV(377, process_vm_writev, 271, compat_sys_process_vm_writev)                                     \
    SAME(378, kcmp, 272, S(0) | S(1))                                                                   \
    SAME(380, sched_setattr, 274, S(0))                                                                 \
    SAME(381, sched_getattr, 275, S(0))                                                                 \
    SAME(382, renameat2, 276, S(0) | S(2))                                                              \
    CONV(383, seccomp, 277, compat_sys_seccomp)                                                         \
    SAME(384, getrandom, 278, 0)                                                                        \
    SAME(385, memfd_create, 279, 0)                                                                     \
    CONV(387, execveat, 281, compat_sys_execveat)                                                       \
    SAME(389, membarrier, 283, 0)                                                                       \
    SAME(390, mlock2, 284, 0)                                                                           \
    SAME(391, copy_file_range, 285, S(0) | S(2))                                                        \
    CONV(392, preadv2, 286, compat_sys_preadv2)                                                         \
    CONV(393, pwritev2, 287, compat_sys_pwritev2)                                                       \
    SAME(397, statx, 291, S(0))                                                                         \
    SAME(398, rseq, 293, 0)                                                                             \
    SAME(403, clock_gettime64, 113, 0)                                                                  \
    SAME(404, clock_settime64, 112, 0)                                                                  \
    SAME(406, clock_getres_time64, 114, 0)                                                              \
    SAME(407, clock_nanosleep_time64, 115, 0)                                                           \
    SAME(408, timer_gettime64, 108, 0)                                                                  \
    SAME(409, timer_settime64, 110, 0)                                                                  \
    SAME(410, timerfd_gettime64, 87, S(0))                                                              \
    SAME(411, timerfd_settime64, 86, S(0))                                                              \
    SAME(412, utimensat_time64, 88, S(0))                                                               \
    CONV(413, pselect6_time64, 72, compat_sys_pselect6_time64)                                          \
    SAME(414, ppoll_time64, 73, 0)                                                                      \
    CONV(417, recvmmsg_time64, 243, compat_sys_recvmmsg_time64)                                         \
    SAME(420, semtimedop_time64, 192, S(0))                                                             \
    CONV(421, rt_sigtimedwait_time64, 137, compat_sys_rt_sigtimedwait_time64)                           \
    CONV(422, futex_time64, 98, compat_sys_futex_time64)                                                \
    SAME(423, sched_rr_get_interval_time64, 127, S(0))                                                  \
    CONV(424, pidfd_send_signal, 424, compat_sys_pidfd_send_signal)                                     \
    SAME(425, io_uring_setup, 425, 0)                                                                   \
    SAME(434, pidfd_open, 434, S(0))                                                                    \
    SAME(435, clone3, 435, 0)                                                                           \
    SAME(436, close_range, 436, 0)                                                                      \
    SAME(437, openat2, 437, S(0))                                                                       \
    SAME(438, pidfd_getfd, 438, S(0) | S(1))                                                            \
    SAME(439, faccessat2, 439, S(0))                                                                    \
    SAME(441, epoll_pwait2, 441, S(0))                                                                  \
    SAME(452, fchmodat2, 452, S(0))

enum { AARCH32_NUMBERS = 453 };

#define ARM32_SAME(nr, name, a64, mask) [nr] = {(uint16_t)((a64) + 1), (uint8_t)(mask), NULL},
#define ARM32_CONV(nr, name, a64, convert) [nr] = {(uint16_t)((a64) + 1), 0, convert},
static const CompatEntry arm32_table[AARCH32_NUMBERS] = {ARM32_CALLS(ARM32_SAME, ARM32_CONV)};
#undef ARM32_SAME
#undef ARM32_CONV

#define ARM32_NAME_SAME(nr, name, a64, mask) [nr] = #name,
#define ARM32_NAME_CONV(nr, name, a64, convert) [nr] = #name,
static const char *const arm32_names[AARCH32_NUMBERS] = {ARM32_CALLS(ARM32_NAME_SAME, ARM32_NAME_CONV)};
#undef ARM32_NAME_SAME
#undef ARM32_NAME_CONV

const CompatAbi kernel_compat_aarch32 = {
    .machine = GUEST_AARCH32,
    .native = GUEST_AARCH64,
    .dispatch = kernel_aarch64_dispatch,
    .numbers = compat_native_aarch64,
    .table = arm32_table,
    .names = arm32_names,
    .count = AARCH32_NUMBERS,
    .beyond = arm_private,
    .stat64_encode = stat64_encode,
    .flock64_packed = 0,
    .pair_aligned = 1,
};

GuestSyscallResult kernel_aarch32_dispatch(KernelTask *task, const GuestSyscall *call) {
    return kernel_compat_dispatch(&kernel_compat_aarch32, task, call);
}
