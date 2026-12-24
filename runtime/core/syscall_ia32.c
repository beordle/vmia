// IA-32's system calls, as Linux's IA32_EMULATION answers them on an x86-64 CPU (refactor/57-ia32.md):
// the int $0x80 of a 32-bit process, with IA-32's numbers (arch/x86/entry/syscalls/syscall_32.tbl)
// and arguments in ebx, ecx, edx, esi, edi, ebp.
//
// Each number is the x86-64 call it is in Linux's table, and runs under that call's lock class.
// Most are that call itself, with the arguments zero-extended (SAME), and those the call takes as
// signed ints sign-extended, as Linux's native handler truncates them; where Linux has a compat_sys_
// handler, a converter answers it (CONV): those every 32-bit ABI shares are core/syscall_compat.c's,
// and here are IA-32's own, as Linux keeps them in arch/x86/: its packed struct stat64 and struct
// flock64, the socketcall and ipc multiplexers, the old mmap and select with their arguments in
// memory, clone's CLONE_BACKWARDS with a struct user_desc for its TLS, the thread areas, and the
// calls that split their 64-bit arguments as IA-32 does. Nothing here knows a host.

#include "syscall_ia32.h"

#include "abi_wire.h"
#include "guest.h"
#include "linux_errno.h"
#include "core/host.h"
#include "core/task/task.h"

#include <stddef.h>
#include <string.h>

static GuestSyscallResult value(int64_t v) { return compat_value(v); }
static int failed(GuestSyscallResult r) { return compat_failed(r); }
static uint64_t sx(uint64_t v) { return compat_sx(v); }
static uint64_t join(uint64_t low, uint64_t high) { return compat_join(low, high); }

// The x86-64 call `number`.
static GuestSyscallResult x86(CompatCall *c, uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                              uint64_t a4, uint64_t a5) {
    return compat_native(c, number, a0, a1, a2, a3, a4, a5);
}

// ---- Files --------------------------------------------------------------------------------------

// IA-32's struct stat64 (arch/x86/include/uapi/asm/stat.h): packed, 96 bytes.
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

static size_t stat64_encode(const CompatStat *s, unsigned char out[128]) {
    Stat64 t = {.dev = s->dev, .ino32 = (uint32_t)s->ino, .mode = s->mode, .nlink = (uint32_t)s->nlink, .uid = s->uid,
                .gid = s->gid, .rdev = s->rdev, .size = s->size, .blksize = (uint32_t)s->blksize,
                .blocks = (uint64_t)s->blocks, .atime = (uint32_t)s->atime, .atime_nsec = (uint32_t)s->atime_nsec,
                .mtime = (uint32_t)s->mtime, .mtime_nsec = (uint32_t)s->mtime_nsec, .ctime = (uint32_t)s->ctime,
                .ctime_nsec = (uint32_t)s->ctime_nsec, .ino = s->ino};
    memcpy(out, &t, sizeof(t));
    return sizeof(t);
}

// The old mmap: its six arguments in an array of words.
static GuestSyscallResult ia32_old_mmap(CompatCall *c) {
    uint32_t words[6];
    if (compat_in(c, c->a[0], words, sizeof(words))) return value(-LINUX_EFAULT);
    if (words[5] & 4095) return value(-LINUX_EINVAL);
    return x86(c, 9, words[0], words[1], words[2], words[3], sx(words[4]), words[5]);
}

// fadvise64(fd, offset low, high, 32-bit len, advice) and fadvise64_64(fd, offset, len, advice),
// sync_file_range(fd, offset, nbytes, flags): IA-32's 64-bit arguments in the next two words.
static GuestSyscallResult ia32_fadvise64(CompatCall *c) {
    const uint64_t *a = c->a;
    return x86(c, 221, sx(a[0]), join(a[1], a[2]), a[3], sx(a[4]), 0, 0);
}
static GuestSyscallResult ia32_fadvise64_64(CompatCall *c) {
    const uint64_t *a = c->a;
    return x86(c, 221, sx(a[0]), join(a[1], a[2]), join(a[3], a[4]), sx(a[5]), 0, 0);
}
static GuestSyscallResult ia32_sync_file_range(CompatCall *c) {
    const uint64_t *a = c->a;
    return x86(c, 277, sx(a[0]), join(a[1], a[2]), join(a[3], a[4]), a[5], 0, 0);
}

// utime(path, struct utimbuf { int32 actime, modtime; })
static GuestSyscallResult ia32_utime(CompatCall *c) {
    uint64_t times = 0;
    if (c->a[1]) {
        int32_t narrow[2];
        if (compat_in(c, c->a[1], narrow, sizeof(narrow))) return value(-LINUX_EFAULT);
        int64_t wide[2] = {narrow[0], narrow[1]};
        if (!(times = compat_put(c, wide, sizeof(wide)))) return value(-LINUX_EFAULT);
    }
    return x86(c, 132, c->a[0], times, 0, 0, 0, 0);
}

// The old select: its five arguments in an array of words (sel_arg_struct).
static GuestSyscallResult ia32_old_select(CompatCall *c) {
    uint32_t words[5];
    if (compat_in(c, c->a[0], words, sizeof(words))) return value(-LINUX_EFAULT);
    for (int i = 0; i < 5; ++i) c->a[i] = words[i];
    return compat_select(c, 0, 0);
}

// ---- Time and processes -------------------------------------------------------------------------

// time(2): x86-64's into nothing, IA-32's 32-bit time_t out.
static GuestSyscallResult ia32_time(CompatCall *c) {
    GuestSyscallResult r = x86(c, 201, 0, 0, 0, 0, 0, 0);
    if (failed(r)) return r;
    int32_t t = (int32_t)r.value;
    if (c->a[0] && compat_out(c, c->a[0], &t, sizeof(t))) return value(-LINUX_EFAULT);
    return value(t);
}

static GuestSyscallResult ia32_waitpid(CompatCall *c) { return compat_wait4(c, c->a[0], c->a[1], c->a[2], 0); }

// clone (CLONE_BACKWARDS: flags, stack, parent_tid, tls, child_tid) as x86-64's order.
static GuestSyscallResult ia32_clone(CompatCall *c) {
    return x86(c, 56, c->a[0], c->a[1], c->a[2], c->a[4], c->a[3], 0);
}

// arch_prctl: an IA-32 program has only do_arch_prctl_common's (CPUID, XSTATE components).
static GuestSyscallResult ia32_arch_prctl(CompatCall *c) {
    if (c->a[0] < 0x1011 || c->a[0] >= 0x2000) return value(-LINUX_EINVAL);
    return x86(c, 158, c->a[0], c->a[1], 0, 0, 0, 0);
}

// ---- Sockets ------------------------------------------------------------------------------------

// socketcall(call, args): IA-32's one entry for the socket calls, its arguments an array of words.
static GuestSyscallResult ia32_socketcall(CompatCall *c) {
    static const unsigned char counts[21] = {0, 3, 3, 3, 2, 3, 3, 3, 4, 4, 4, 6, 6, 2, 5, 5, 3, 3, 4, 5, 4};
    uint32_t call = (uint32_t)c->a[0];
    if (call < 1 || call > 20) return value(-LINUX_EINVAL);
    uint32_t words[6] = {0};
    if (compat_in(c, c->a[1], words, counts[call] * sizeof(uint32_t))) return value(-LINUX_EFAULT);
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
    case 14: return compat_setsockopt(c, a[0], a[1], a[2], a[3], a[4]);
    case 15: return compat_getsockopt(c, a[0], a[1], a[2], a[3], a[4]);
    case 16: return compat_sendmsg(c, a[0], a[1], a[2]);
    case 17: return compat_recvmsg(c, a[0], a[1], a[2]);
    case 18: return x86(c, 288, fd, a[1], a[2], a[3], 0, 0);    // accept4
    case 19: return compat_mmsg(c, a[0], a[1], a[2], a[3], a[4], 1, 0);
    default: return compat_mmsg(c, a[0], a[1], a[2], a[3], 0, 0, 0);
    }
}

// ---- System V IPC -------------------------------------------------------------------------------
//
// IA-32 reaches it through ipc(2), one entry for all of it, and since Linux 5.1 through calls of
// its own (core/syscall_compat.c converts their structures).

// shmat: the address it attached at, which ipc(2) stores at `result` (a 32-bit word).
static GuestSyscallResult shmat_ia32(CompatCall *c, uint64_t id, uint64_t address, uint64_t flags, uint64_t result) {
    GuestSyscallResult r = x86(c, 30, sx(id), address, flags, 0, 0, 0);
    if (failed(r) || !result) return r;
    uint32_t at = (uint32_t)r.value;
    return compat_out(c, result, &at, sizeof(at)) ? value(-LINUX_EFAULT) : value(0);
}

// ipc(call, first, second, third, ptr, fifth): the call's version in its high half.
static GuestSyscallResult ia32_ipc(CompatCall *c) {
    enum { SEMOP = 1, SEMGET, SEMCTL, SEMTIMEDOP, MSGSND = 11, MSGRCV, MSGGET, MSGCTL, SHMAT = 21, SHMDT, SHMGET, SHMCTL };
    uint32_t call = (uint32_t)c->a[0] & 0xffff, version = (uint32_t)c->a[0] >> 16;
    uint64_t first = c->a[1], second = c->a[2], third = c->a[3], ptr = c->a[4], fifth = c->a[5];
    switch (call) {
    case SEMOP: return compat_semtimedop(c, first, ptr, second, 0);
    case SEMTIMEDOP: return compat_semtimedop(c, first, ptr, second, fifth);
    case SEMGET: return x86(c, 64, sx(first), sx(second), third, 0, 0, 0);
    case SEMCTL: { // the union semun is at ptr
        uint32_t arg;
        if (!ptr || compat_in(c, ptr, &arg, sizeof(arg))) return value(-LINUX_EFAULT);
        return compat_ipcctl(c, 's', first, second, third, arg);
    }
    case MSGSND: return compat_msgsnd(c, first, ptr, second, third);
    case MSGRCV:
        if (!version) { // struct ipc_kludge {msgp, msgtyp}
            uint32_t kludge[2];
            if (!ptr || compat_in(c, ptr, kludge, sizeof(kludge))) return value(-LINUX_EFAULT);
            return compat_msgrcv(c, first, kludge[0], second, kludge[1], third);
        }
        return compat_msgrcv(c, first, ptr, second, fifth, third);
    case MSGGET: return x86(c, 68, sx(first), sx(second), 0, 0, 0, 0);
    case MSGCTL: return compat_ipcctl(c, 'm', first, 0, second, ptr);
    case SHMAT: return version == 1 ? value(-LINUX_EINVAL) : shmat_ia32(c, first, ptr, second, third);
    case SHMDT: return x86(c, 67, ptr, 0, 0, 0, 0, 0);
    case SHMGET: return x86(c, 29, sx(first), second, sx(third), 0, 0, 0);
    case SHMCTL: return compat_ipcctl(c, 'h', first, 0, second, ptr);
    default: return value(-LINUX_ENOSYS);
    }
}

// ---- Thread areas -------------------------------------------------------------------------------

static GuestSyscallResult thread_area_ia32(CompatCall *c, int set) {
    const HostTask *tasks = c->task->process->host ? c->task->process->host->task : NULL;
    if (!tasks || !tasks->tls_area) return value(-LINUX_ENOSYS);
    LinuxUserDesc desc;
    if (compat_in(c, c->a[0], &desc, sizeof(desc))) return value(-LINUX_EFAULT);
    int32_t asked = desc.entry;
    int64_t result = tasks->tls_area(c->task, set, &desc);
    if (result) return value(result);
    // set_thread_area writes back the entry it allocated; get_thread_area the whole descriptor.
    if (set && asked != -1) return value(0);
    return value(compat_out(c, c->a[0], &desc, set ? sizeof(desc.entry) : sizeof(desc)));
}

static GuestSyscallResult ia32_set_thread_area(CompatCall *c) { return thread_area_ia32(c, 1); }
static GuestSyscallResult ia32_get_thread_area(CompatCall *c) { return thread_area_ia32(c, 0); }

// ---- The table ----------------------------------------------------------------------------------
//
// SAME(nr, name, x86, signed): IA-32's call `nr` is x86-64's `x86`, its arguments zero-extended
// but those in the `signed` mask (bit i: argument i), sign-extended.
// CONV(nr, name, x86, convert): `convert` answers it, under x86-64's `x86` lock class (set_thread_area
// and get_thread_area under arch_prctl's, the x86-64 call that sets a thread's TLS base).
// IA-32's oldstat, oldfstat and oldlstat (struct __old_kernel_stat) are not here: no C library
// since Linux 1.x calls them (refactor/57-ia32.md).
#define S(i) (1u << (i))
#define IA32_CALLS(SAME, CONV)                                                                           \
    SAME(1, exit, 60, S(0))                                                                              \
    SAME(2, fork, 57, 0)                                                                                 \
    SAME(3, read, 0, S(0))                                                                               \
    SAME(4, write, 1, S(0))                                                                              \
    SAME(5, open, 2, 0)                                                                                  \
    SAME(6, close, 3, S(0))                                                                              \
    CONV(7, waitpid, 61, ia32_waitpid)                                                                   \
    SAME(8, creat, 85, 0)                                                                                \
    SAME(9, link, 86, 0)                                                                                 \
    SAME(10, unlink, 87, 0)                                                                              \
    CONV(11, execve, 59, compat_sys_execve)                                                              \
    SAME(12, chdir, 80, 0)                                                                               \
    CONV(13, time, 201, ia32_time)                                                                       \
    SAME(14, mknod, 133, 0)                                                                              \
    SAME(15, chmod, 90, 0)                                                                               \
    CONV(19, lseek, 8, compat_sys_lseek)                                                                 \
    SAME(20, getpid, 39, 0)                                                                              \
    SAME(21, mount, 165, 0)                                                                              \
    SAME(26, ptrace, 101, S(0) | S(1))                                                                   \
    SAME(27, alarm, 37, 0)                                                                               \
    SAME(29, pause, 34, 0)                                                                               \
    SAME(33, access, 21, 0)                                                                              \
    SAME(36, sync, 162, 0)                                                                               \
    SAME(37, kill, 62, S(0) | S(1))                                                                      \
    SAME(38, rename, 82, 0)                                                                              \
    SAME(39, mkdir, 83, 0)                                                                               \
    SAME(40, rmdir, 84, 0)                                                                               \
    SAME(41, dup, 32, S(0))                                                                              \
    SAME(42, pipe, 22, 0)                                                                                \
    CONV(43, times, 100, compat_sys_times)                                                               \
    SAME(45, brk, 12, 0)                                                                                 \
    SAME(51, acct, 163, 0)                                                                               \
    SAME(52, umount2, 166, 0)                                                                            \
    SAME(54, ioctl, 16, S(0))                                                                            \
    CONV(55, fcntl, 72, compat_sys_fcntl)                                                                \
    SAME(57, setpgid, 109, S(0) | S(1))                                                                  \
    SAME(60, umask, 95, 0)                                                                               \
    SAME(61, chroot, 161, 0)                                                                             \
    SAME(63, dup2, 33, S(0) | S(1))                                                                      \
    SAME(64, getppid, 110, 0)                                                                            \
    SAME(65, getpgrp, 111, 0)                                                                            \
    SAME(66, setsid, 112, 0)                                                                             \
    CONV(67, sigaction, 13, compat_sys_sigaction)                                                        \
    CONV(72, sigsuspend, 130, compat_sys_sigsuspend)                                                     \
    CONV(73, sigpending, 127, compat_sys_sigpending)                                                     \
    SAME(74, sethostname, 170, 0)                                                                        \
    CONV(75, setrlimit, 160, compat_sys_setrlimit)                                                       \
    CONV(76, getrlimit, 97, compat_sys_getrlimit)                                                        \
    CONV(77, getrusage, 98, compat_sys_getrusage)                                                        \
    CONV(78, gettimeofday, 96, compat_sys_gettimeofday)                                                  \
    CONV(79, settimeofday, 164, compat_sys_settimeofday)                                                 \
    SAME(83, symlink, 88, 0)                                                                             \
    SAME(85, readlink, 89, 0)                                                                            \
    SAME(87, swapon, 167, 0)                                                                             \
    SAME(88, reboot, 169, S(0) | S(1))                                                                   \
    CONV(90, mmap, 9, ia32_old_mmap)                                                                     \
    SAME(91, munmap, 11, 0)                                                                              \
    CONV(92, truncate, 76, compat_sys_truncate)                                                          \
    CONV(93, ftruncate, 77, compat_sys_ftruncate)                                                        \
    SAME(94, fchmod, 91, S(0))                                                                           \
    SAME(96, getpriority, 140, S(1))                                                                     \
    SAME(97, setpriority, 141, S(1) | S(2))                                                              \
    CONV(99, statfs, 137, compat_sys_statfs)                                                             \
    CONV(100, fstatfs, 138, compat_sys_fstatfs)                                                          \
    CONV(102, socketcall, 42, ia32_socketcall)                                                           \
    SAME(103, syslog, 103, 0)                                                                            \
    CONV(104, setitimer, 38, compat_sys_setitimer)                                                       \
    CONV(105, getitimer, 36, compat_sys_getitimer)                                                       \
    CONV(106, stat, 4, compat_sys_newstat)                                                               \
    CONV(107, lstat, 6, compat_sys_newlstat)                                                             \
    CONV(108, fstat, 5, compat_sys_newfstat)                                                             \
    SAME(111, vhangup, 153, 0)                                                                           \
    CONV(114, wait4, 61, compat_sys_wait4)                                                               \
    SAME(115, swapoff, 168, 0)                                                                           \
    CONV(116, sysinfo, 99, compat_sys_sysinfo)                                                           \
    CONV(117, ipc, 30, ia32_ipc)                                                                         \
    SAME(118, fsync, 74, S(0))                                                                           \
    CONV(119, sigreturn, 15, compat_sys_sigreturn)                                                       \
    CONV(120, clone, 56, ia32_clone)                                                                     \
    SAME(121, setdomainname, 171, 0)                                                                     \
    SAME(122, uname, 63, 0)                                                                              \
    SAME(125, mprotect, 10, 0)                                                                           \
    CONV(126, sigprocmask, 14, compat_sys_sigprocmask)                                                   \
    SAME(132, getpgid, 121, S(0))                                                                        \
    SAME(133, fchdir, 81, S(0))                                                                          \
    SAME(136, personality, 135, 0)                                                                       \
    CONV(140, _llseek, 8, compat_sys_llseek)                                                             \
    CONV(141, getdents, 217, compat_sys_getdents)                                                        \
    CONV(142, _newselect, 23, compat_sys_newselect)                                                      \
    SAME(143, flock, 73, S(0))                                                                           \
    SAME(144, msync, 26, 0)                                                                              \
    CONV(145, readv, 19, compat_sys_readv)                                                               \
    CONV(146, writev, 20, compat_sys_writev)                                                             \
    SAME(147, getsid, 124, S(0))                                                                         \
    SAME(148, fdatasync, 75, S(0))                                                                       \
    SAME(150, mlock, 149, 0)                                                                             \
    SAME(151, munlock, 150, 0)                                                                           \
    SAME(152, mlockall, 151, 0)                                                                          \
    SAME(153, munlockall, 152, 0)                                                                        \
    SAME(154, sched_setparam, 142, S(0))                                                                 \
    SAME(155, sched_getparam, 143, S(0))                                                                 \
    SAME(156, sched_setscheduler, 144, S(0) | S(1))                                                      \
    SAME(157, sched_getscheduler, 145, S(0))                                                             \
    SAME(158, sched_yield, 24, 0)                                                                        \
    SAME(159, sched_get_priority_max, 146, S(0))                                                         \
    SAME(160, sched_get_priority_min, 147, S(0))                                                         \
    CONV(161, sched_rr_get_interval, 148, compat_sys_sched_rr_get_interval)                              \
    CONV(162, nanosleep, 35, compat_sys_nanosleep)                                                       \
    SAME(163, mremap, 25, 0)                                                                             \
    SAME(168, poll, 7, S(2))                                                                             \
    CONV(172, prctl, 157, compat_sys_prctl)                                                              \
    CONV(173, rt_sigreturn, 15, compat_sys_rt_sigreturn)                                                 \
    CONV(174, rt_sigaction, 13, compat_sys_rt_sigaction)                                                 \
    SAME(175, rt_sigprocmask, 14, S(0))                                                                  \
    SAME(176, rt_sigpending, 127, 0)                                                                     \
    CONV(177, rt_sigtimedwait, 128, compat_sys_rt_sigtimedwait)                                          \
    CONV(178, rt_sigqueueinfo, 129, compat_sys_rt_sigqueueinfo)                                          \
    SAME(179, rt_sigsuspend, 130, 0)                                                                     \
    CONV(180, pread64, 17, compat_sys_pread64)                                                           \
    CONV(181, pwrite64, 18, compat_sys_pwrite64)                                                         \
    SAME(183, getcwd, 79, 0)                                                                             \
    SAME(184, capget, 125, 0)                                                                            \
    SAME(185, capset, 126, 0)                                                                            \
    CONV(186, sigaltstack, 131, compat_sys_sigaltstack)                                                  \
    CONV(187, sendfile, 40, compat_sys_sendfile)                                                         \
    SAME(190, vfork, 58, 0)                                                                              \
    CONV(191, ugetrlimit, 97, compat_sys_getrlimit)                                                      \
    CONV(192, mmap2, 9, compat_sys_mmap2)                                                                \
    CONV(193, truncate64, 76, compat_sys_truncate64)                                                     \
    CONV(194, ftruncate64, 77, compat_sys_ftruncate64)                                                   \
    CONV(195, stat64, 4, compat_sys_stat64)                                                              \
    CONV(196, lstat64, 6, compat_sys_lstat64)                                                            \
    CONV(197, fstat64, 5, compat_sys_fstat64)                                                            \
    SAME(198, lchown32, 94, 0)                                                                           \
    SAME(199, getuid32, 102, 0)                                                                          \
    SAME(200, getgid32, 104, 0)                                                                          \
    SAME(201, geteuid32, 107, 0)                                                                         \
    SAME(202, getegid32, 108, 0)                                                                         \
    SAME(203, setreuid32, 113, 0)                                                                        \
    SAME(204, setregid32, 114, 0)                                                                        \
    SAME(205, getgroups32, 115, S(0))                                                                    \
    SAME(206, setgroups32, 116, S(0))                                                                    \
    SAME(207, fchown32, 93, S(0))                                                                        \
    SAME(208, setresuid32, 117, 0)                                                                       \
    SAME(209, getresuid32, 118, 0)                                                                       \
    SAME(210, setresgid32, 119, 0)                                                                       \
    SAME(211, getresgid32, 120, 0)                                                                       \
    SAME(212, chown32, 92, 0)                                                                            \
    SAME(213, setuid32, 105, 0)                                                                          \
    SAME(214, setgid32, 106, 0)                                                                          \
    SAME(215, setfsuid32, 122, 0)                                                                        \
    SAME(216, setfsgid32, 123, 0)                                                                        \
    SAME(220, getdents64, 217, S(0))                                                                     \
    SAME(217, pivot_root, 155, 0)                                                                        \
    SAME(218, mincore, 27, 0)                                                                            \
    SAME(219, madvise, 28, 0)                                                                            \
    CONV(221, fcntl64, 72, compat_sys_fcntl64)                                                           \
    SAME(224, gettid, 186, 0)                                                                            \
    CONV(225, readahead, 187, compat_sys_readahead)                                                      \
    SAME(226, setxattr, 188, 0)                                                                          \
    SAME(227, lsetxattr, 189, 0)                                                                         \
    SAME(228, fsetxattr, 190, S(0))                                                                      \
    SAME(229, getxattr, 191, 0)                                                                          \
    SAME(230, lgetxattr, 192, 0)                                                                         \
    SAME(231, fgetxattr, 193, S(0))                                                                      \
    SAME(232, listxattr, 194, 0)                                                                         \
    SAME(233, llistxattr, 195, 0)                                                                        \
    SAME(234, flistxattr, 196, S(0))                                                                     \
    SAME(235, removexattr, 197, 0)                                                                       \
    SAME(236, lremovexattr, 198, 0)                                                                      \
    SAME(237, fremovexattr, 199, S(0))                                                                   \
    SAME(238, tkill, 200, S(0) | S(1))                                                                   \
    SAME(239, sendfile64, 40, S(0) | S(1))                                                               \
    CONV(240, futex, 202, compat_sys_futex)                                                              \
    SAME(241, sched_setaffinity, 203, S(0))                                                              \
    SAME(242, sched_getaffinity, 204, S(0))                                                              \
    CONV(243, set_thread_area, 158, ia32_set_thread_area)                                                \
    CONV(244, get_thread_area, 158, ia32_get_thread_area)                                                \
    CONV(250, fadvise64, 221, ia32_fadvise64)                                                            \
    SAME(252, exit_group, 231, S(0))                                                                     \
    SAME(254, epoll_create, 213, S(0))                                                                   \
    SAME(255, epoll_ctl, 233, S(0) | S(2))                                                               \
    SAME(256, epoll_wait, 232, S(0) | S(3))                                                              \
    SAME(258, set_tid_address, 218, 0)                                                                   \
    CONV(259, timer_create, 222, compat_sys_timer_create)                                                \
    CONV(260, timer_settime, 223, compat_sys_timer_settime)                                              \
    CONV(261, timer_gettime, 224, compat_sys_timer_gettime)                                              \
    SAME(262, timer_getoverrun, 225, 0)                                                                  \
    SAME(263, timer_delete, 226, 0)                                                                      \
    CONV(264, clock_settime, 227, compat_sys_clock_settime)                                              \
    CONV(265, clock_gettime, 228, compat_sys_clock_gettime)                                              \
    CONV(266, clock_getres, 229, compat_sys_clock_getres)                                                \
    CONV(267, clock_nanosleep, 230, compat_sys_clock_nanosleep)                                          \
    CONV(268, statfs64, 137, compat_sys_statfs64)                                                        \
    CONV(269, fstatfs64, 138, compat_sys_fstatfs64)                                                      \
    SAME(270, tgkill, 234, S(0) | S(1) | S(2))                                                           \
    CONV(271, utimes, 235, compat_sys_utimes)                                                            \
    CONV(272, fadvise64_64, 221, ia32_fadvise64_64)                                                      \
    CONV(284, waitid, 247, compat_sys_waitid)                                                            \
    SAME(289, ioprio_set, 251, 0)                                                                        \
    SAME(290, ioprio_get, 252, 0)                                                                        \
    SAME(291, inotify_init, 253, 0)                                                                      \
    SAME(292, inotify_add_watch, 254, S(0))                                                              \
    SAME(293, inotify_rm_watch, 255, S(0) | S(1))                                                        \
    SAME(295, openat, 257, S(0))                                                                         \
    SAME(296, mkdirat, 258, S(0))                                                                        \
    SAME(297, mknodat, 259, S(0))                                                                        \
    SAME(298, fchownat, 260, S(0))                                                                       \
    CONV(299, futimesat, 261, compat_sys_futimesat)                                                      \
    CONV(300, fstatat64, 262, compat_sys_fstatat64)                                                      \
    SAME(301, unlinkat, 263, S(0))                                                                       \
    SAME(302, renameat, 264, S(0) | S(2))                                                                \
    SAME(303, linkat, 265, S(0) | S(2))                                                                  \
    SAME(304, symlinkat, 266, S(1))                                                                      \
    SAME(305, readlinkat, 267, S(0))                                                                     \
    SAME(306, fchmodat, 268, S(0))                                                                       \
    SAME(307, faccessat, 269, S(0))                                                                      \
    CONV(308, pselect6, 270, compat_sys_pselect6)                                                        \
    CONV(309, ppoll, 271, compat_sys_ppoll)                                                              \
    SAME(310, unshare, 272, 0)                                                                           \
    SAME(311, set_robust_list, 273, 0)                                                                   \
    SAME(312, get_robust_list, 274, S(0))                                                                \
    SAME(313, splice, 275, S(0) | S(2))                                                                  \
    CONV(314, sync_file_range, 277, ia32_sync_file_range)                                                \
    SAME(315, tee, 276, S(0) | S(1))                                                                     \
    CONV(316, vmsplice, 278, compat_sys_vmsplice)                                                        \
    SAME(318, getcpu, 309, 0)                                                                            \
    SAME(319, epoll_pwait, 281, S(0) | S(3))                                                             \
    CONV(320, utimensat, 280, compat_sys_utimensat)                                                      \
    SAME(321, signalfd, 282, S(0))                                                                       \
    SAME(322, timerfd_create, 283, 0)                                                                    \
    SAME(323, eventfd, 284, 0)                                                                           \
    CONV(324, fallocate, 285, compat_sys_fallocate)                                                      \
    CONV(325, timerfd_settime, 286, compat_sys_timerfd_settime)                                          \
    CONV(326, timerfd_gettime, 287, compat_sys_timerfd_gettime)                                          \
    SAME(327, signalfd4, 289, S(0))                                                                      \
    SAME(328, eventfd2, 290, 0)                                                                          \
    SAME(329, epoll_create1, 291, 0)                                                                     \
    SAME(330, dup3, 292, S(0) | S(1))                                                                    \
    SAME(331, pipe2, 293, 0)                                                                             \
    SAME(332, inotify_init1, 294, 0)                                                                     \
    CONV(333, preadv, 295, compat_sys_preadv)                                                            \
    CONV(334, pwritev, 296, compat_sys_pwritev)                                                          \
    CONV(335, rt_tgsigqueueinfo, 297, compat_sys_rt_tgsigqueueinfo)                                      \
    SAME(336, perf_event_open, 298, S(1) | S(2) | S(3))                                                  \
    CONV(337, recvmmsg, 299, compat_sys_recvmmsg)                                                        \
    SAME(340, prlimit64, 302, S(0))                                                                      \
    SAME(344, syncfs, 306, S(0))                                                                         \
    CONV(345, sendmmsg, 307, compat_sys_sendmmsg)                                                        \
    SAME(346, setns, 308, S(0))                                                                          \
    SAME(349, kcmp, 312, S(0) | S(1))                                                                    \
    SAME(351, sched_setattr, 314, S(0))                                                                  \
    SAME(352, sched_getattr, 315, S(0))                                                                  \
    SAME(353, renameat2, 316, S(0) | S(2))                                                               \
    CONV(354, seccomp, 317, compat_sys_seccomp)                                                          \
    SAME(355, getrandom, 318, 0)                                                                         \
    SAME(356, memfd_create, 319, 0)                                                                      \
    CONV(358, execveat, 322, compat_sys_execveat)                                                        \
    SAME(359, socket, 41, 0)                                                                             \
    SAME(360, socketpair, 53, 0)                                                                         \
    SAME(361, bind, 49, S(0))                                                                            \
    SAME(362, connect, 42, S(0))                                                                         \
    SAME(363, listen, 50, S(0) | S(1))                                                                   \
    SAME(364, accept4, 288, S(0))                                                                        \
    CONV(365, getsockopt, 55, compat_sys_getsockopt)                                                     \
    CONV(366, setsockopt, 54, compat_sys_setsockopt)                                                     \
    SAME(367, getsockname, 51, S(0))                                                                     \
    SAME(368, getpeername, 52, S(0))                                                                     \
    SAME(369, sendto, 44, S(0))                                                                          \
    CONV(370, sendmsg, 46, compat_sys_sendmsg)                                                           \
    SAME(371, recvfrom, 45, S(0))                                                                        \
    CONV(372, recvmsg, 47, compat_sys_recvmsg)                                                           \
    SAME(373, shutdown, 48, S(0))                                                                        \
    SAME(375, membarrier, 324, 0)                                                                        \
    SAME(376, mlock2, 325, 0)                                                                            \
    SAME(377, copy_file_range, 326, S(0) | S(2))                                                         \
    SAME(383, statx, 332, S(0))                                                                          \
    SAME(393, semget, 64, S(0) | S(1))                                                                   \
    CONV(394, semctl, 66, compat_sys_semctl)                                                             \
    SAME(395, shmget, 29, S(0) | S(2))                                                                   \
    CONV(396, shmctl, 31, compat_sys_shmctl)                                                             \
    SAME(397, shmat, 30, S(0))                                                                           \
    SAME(398, shmdt, 67, 0)                                                                              \
    SAME(399, msgget, 68, S(0) | S(1))                                                                   \
    CONV(400, msgsnd, 69, compat_sys_msgsnd)                                                             \
    CONV(401, msgrcv, 70, compat_sys_msgrcv)                                                             \
    CONV(402, msgctl, 71, compat_sys_msgctl)                                                             \
    SAME(403, clock_gettime64, 228, 0)                                                                   \
    SAME(404, clock_settime64, 227, 0)                                                                   \
    SAME(406, clock_getres_time64, 229, 0)                                                               \
    SAME(407, clock_nanosleep_time64, 230, 0)                                                            \
    SAME(408, timer_gettime64, 224, 0)                                                                   \
    SAME(409, timer_settime64, 223, 0)                                                                   \
    SAME(410, timerfd_gettime64, 287, S(0))                                                              \
    SAME(411, timerfd_settime64, 286, S(0))                                                              \
    SAME(412, utimensat_time64, 280, S(0))                                                               \
    CONV(413, pselect6_time64, 270, compat_sys_pselect6_time64)                                          \
    SAME(414, ppoll_time64, 271, 0)                                                                      \
    SAME(420, semtimedop_time64, 220, S(0))                                                              \
    CONV(417, recvmmsg_time64, 299, compat_sys_recvmmsg_time64)                                          \
    CONV(422, futex_time64, 202, compat_sys_futex_time64)                                                \
    SAME(423, sched_rr_get_interval_time64, 148, S(0))                                                   \
    CONV(424, pidfd_send_signal, 424, compat_sys_pidfd_send_signal)                                      \
    SAME(425, io_uring_setup, 425, 0)                                                                    \
    SAME(434, pidfd_open, 434, S(0))                                                                     \
    SAME(435, clone3, 435, 0)                                                                            \
    SAME(436, close_range, 436, 0)                                                                       \
    SAME(437, openat2, 437, S(0))                                                                        \
    SAME(438, pidfd_getfd, 438, S(0) | S(1))                                                             \
    SAME(439, faccessat2, 439, S(0))                                                                     \
    CONV(30, utime, 132, ia32_utime)                                                                     \
    CONV(82, select, 23, ia32_old_select)                                                                \
    CONV(347, process_vm_readv, 310, compat_sys_process_vm_readv)                                        \
    CONV(348, process_vm_writev, 311, compat_sys_process_vm_writev)                                      \
    CONV(378, preadv2, 327, compat_sys_preadv2)                                                          \
    CONV(379, pwritev2, 328, compat_sys_pwritev2)                                                        \
    CONV(384, arch_prctl, 158, ia32_arch_prctl)                                                          \
    SAME(386, rseq, 334, 0)                                                                              \
    CONV(421, rt_sigtimedwait_time64, 128, compat_sys_rt_sigtimedwait_time64)                            \
    SAME(441, epoll_pwait2, 441, S(0))                                                                   \
    SAME(452, fchmodat2, 452, S(0))                                                                      \
    SAME(123, modify_ldt, 154, S(0))

enum { IA32_NUMBERS = 467 };

#define IA32_SAME(nr, name, x86, mask) [nr] = {(uint16_t)((x86) + 1), (uint8_t)(mask), NULL},
#define IA32_CONV(nr, name, x86, convert) [nr] = {(uint16_t)((x86) + 1), 0, convert},
static const CompatEntry ia32_table[IA32_NUMBERS] = {IA32_CALLS(IA32_SAME, IA32_CONV)};
#undef IA32_SAME
#undef IA32_CONV

#define IA32_NAME_SAME(nr, name, x86, mask) [nr] = #name,
#define IA32_NAME_CONV(nr, name, x86, convert) [nr] = #name,
static const char *const ia32_names[IA32_NUMBERS] = {IA32_CALLS(IA32_NAME_SAME, IA32_NAME_CONV)};
#undef IA32_NAME_SAME
#undef IA32_NAME_CONV

const CompatAbi kernel_compat_ia32 = {
    .machine = GUEST_I386,
    .native = GUEST_X86_64,
    .dispatch = kernel_x86_64_dispatch,
    .numbers = compat_native_x86_64,
    .table = ia32_table,
    .names = ia32_names,
    .count = IA32_NUMBERS,
    .stat64_encode = stat64_encode,
    .flock64_packed = 1,
    .pair_aligned = 0,
};

GuestSyscallResult kernel_ia32_dispatch(KernelTask *task, const GuestSyscall *call) {
    return kernel_compat_dispatch(&kernel_compat_ia32, task, call);
}
