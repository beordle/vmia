// ARM's system calls (EABI: the number in r7, the arguments in r0 to r6), with the numbers of
// arch/arm/tools/syscall.tbl, as the compat layer of an arm64 kernel answers them (refactor/58-arm32.md,
// section 7). The conversions are core/syscall_compat32.c's; here are the numbers and what only ARM has:
// O_* flags that are AArch64's, a struct epoll_event with its data aligned, calls that order their
// 64-bit arguments so that they fit in the registers, and the private calls (__ARM_NR_*).

#include "syscall_compat32.h"

#include "linux_errno.h"
#include "core/host.h"
#include "core/task/task.h"

#include <string.h>

static GuestSyscallResult value(int64_t v) { return (GuestSyscallResult){.value = v}; }
static int failed(GuestSyscallResult r) { return r.exited || r.value < 0; }
static uint64_t join(uint64_t low, uint64_t high) { return (uint32_t)low | (uint64_t)(uint32_t)high << 32; }
static uint64_t sx(uint64_t value) { return (uint64_t)(int64_t)(int32_t)value; }

static uint64_t open_flags(uint64_t raw) {
    return kernel_open_flags_to_x86_64(kernel_open_flags_from_arch(GUEST_ARM, raw));
}

static GuestSyscallResult open_file(Compat32 *c) {
    return compat32_x86(c, 2, c->a[0], open_flags(c->a[1]), c->a[2], 0, 0, 0);
}

static GuestSyscallResult openat_file(Compat32 *c) {
    return compat32_x86(c, 257, sx(c->a[0]), c->a[1], open_flags(c->a[2]), c->a[3], 0, 0);
}

// openat2(dirfd, path, struct open_how *, size): the flags are the structure's first field. What a
// longer structure than this holds must be zero, which the x86-64 call checks where it lies: such a
// one is copied too, up to a page as Linux's.
static GuestSyscallResult openat2_file(Compat32 *c) {
    unsigned char how[4096];
    uint64_t size = c->a[3], flags;
    if (size < 24) return value(-LINUX_EINVAL);
    if (size > sizeof(how)) return value(-LINUX_E2BIG);
    if (compat32_in(c, c->a[2], how, size)) return value(-LINUX_EFAULT);
    memcpy(&flags, how, sizeof(flags));
    flags = open_flags(flags);
    memcpy(how, &flags, sizeof(flags));
    uint64_t wide = compat32_put(c, how, size);
    return wide ? compat32_x86(c, 437, sx(c->a[0]), c->a[1], wide, size, 0, 0) : value(-LINUX_EFAULT);
}

static GuestSyscallResult pipe2(Compat32 *c) {
    return compat32_x86(c, 293, c->a[0], open_flags(c->a[1]), 0, 0, 0, 0);
}

// struct epoll_event: x86-64's is packed to 12 bytes, ARM's has its data at 8.
typedef struct { uint32_t events, pad; uint64_t data; } EpollEvent;
typedef struct __attribute__((packed)) { uint32_t events; uint64_t data; } EpollEventPacked;
_Static_assert(sizeof(EpollEvent) == 16 && sizeof(EpollEventPacked) == 12, "struct epoll_event");

static GuestSyscallResult epoll_ctl(Compat32 *c) {
    uint64_t event = 0;
    enum { EPOLL_CTL_DEL = 2 };
    if (c->a[3] && (uint32_t)c->a[1] != EPOLL_CTL_DEL) {
        EpollEvent e;
        if (compat32_in(c, c->a[3], &e, sizeof(e))) return value(-LINUX_EFAULT);
        EpollEventPacked p = {e.events, e.data};
        if (!(event = compat32_put(c, &p, sizeof(p)))) return value(-LINUX_EFAULT);
    }
    return compat32_x86(c, 233, sx(c->a[0]), c->a[1], sx(c->a[2]), event, 0, 0);
}

// epoll_wait(epfd, events, maxevents, timeout), epoll_pwait (and a mask and its size) and
// epoll_pwait2, whose timeout is a structure. No more events a call than fit in the scratch.
static GuestSyscallResult epoll_wait(Compat32 *c) {
    enum { MOST = 1024 };
    uint64_t number = kernel_compat32_x86_number(GUEST_ARM, c->call->number), most = sx(c->a[2]);
    if ((int64_t)most <= 0) return compat32_x86(c, number, sx(c->a[0]), c->a[1], most, 0, 0, 0); // EINVAL, after EBADF
    if (most > MOST) most = MOST;
    uint64_t wide = compat32_scratch(c, (size_t)most * sizeof(EpollEventPacked));
    if (!wide) return value(-LINUX_EFAULT);
    GuestSyscallResult r = compat32_x86(c, number, sx(c->a[0]), wide, most, number == 441 ? c->a[3] : sx(c->a[3]),
                                        c->a[4], c->a[5]);
    if (failed(r)) return r;
    for (int64_t i = 0; i < r.value; ++i) {
        EpollEventPacked p;
        if (compat32_in(c, wide + (uint64_t)i * sizeof(p), &p, sizeof(p))) return value(-LINUX_EFAULT);
        EpollEvent e = {.events = p.events, .data = p.data};
        if (compat32_out(c, c->a[1] + (uint64_t)i * sizeof(e), &e, sizeof(e))) return value(-LINUX_EFAULT);
    }
    return r;
}

// uname: the machine a 32-bit program sees, that of the CPU model (an ARMv7).
static GuestSyscallResult uname(Compat32 *c) {
    enum { FIELD = 65, MACHINE = 4 * FIELD };
    static const char machine[FIELD] = "armv7l";
    GuestSyscallResult r = compat32_x86(c, 63, c->a[0], 0, 0, 0, 0, 0);
    if (failed(r)) return r;
    return compat32_out(c, c->a[0] + MACHINE, machine, sizeof(machine)) ? value(-LINUX_EFAULT) : r;
}

// send and recv: sendto and recvfrom without an address.
static GuestSyscallResult send_message(Compat32 *c) {
    return compat32_x86(c, kernel_compat32_x86_number(GUEST_ARM, c->call->number), sx(c->a[0]), c->a[1], c->a[2], c->a[3], 0, 0);
}

// arm_fadvise64_64(fd, advice, offset, length) and sync_file_range2(fd, flags, offset, length).
static GuestSyscallResult fadvise64_64(Compat32 *c) {
    const uint64_t *a = c->a;
    return compat32_x86(c, 221, sx(a[0]), join(a[2], a[3]), join(a[4], a[5]), sx(a[1]), 0, 0);
}
static GuestSyscallResult sync_file_range2(Compat32 *c) {
    const uint64_t *a = c->a;
    return compat32_x86(c, 277, sx(a[0]), join(a[2], a[3]), join(a[4], a[5]), a[1], 0, 0);
}

// cacheflush(start, end, flags): the translations of code follow the writes to it by themselves (as
// they do for x86 guests), so there is nothing to flush; the range is checked as Linux's do_cache_op.
static GuestSyscallResult cacheflush(Compat32 *c) {
    return value(c->a[1] < c->a[0] || c->a[2] ? -LINUX_EINVAL : 0);
}

// set_tls(value) and get_tls: the thread pointer programs read (TPIDRURO).
static GuestSyscallResult set_tls(Compat32 *c) {
    const HostTask *tasks = c->task->process->host ? c->task->process->host->task : NULL;
    if (!tasks || !tasks->thread_bases) return value(-LINUX_ENOSYS);
    uint64_t bases[2] = {c->a[0], 0};
    tasks->thread_bases(c->task, 1, bases);
    return value(0);
}
static GuestSyscallResult get_tls(Compat32 *c) {
    const HostTask *tasks = c->task->process->host ? c->task->process->host->task : NULL;
    if (!tasks || !tasks->thread_bases) return value(-LINUX_ENOSYS);
    uint64_t bases[2] = {0, 0};
    tasks->thread_bases(c->task, 0, bases);
    return value((int64_t)(uint32_t)bases[0]);
}

#define S(i) (1u << (i))
static const Compat32Entry arm_calls[COMPAT32_NUMBERS] = {
    COMPAT32_SAME(1, exit, 60, S(0))
    COMPAT32_SAME(2, fork, 57, 0)
    COMPAT32_SAME(3, read, 0, S(0))
    COMPAT32_SAME(4, write, 1, S(0))
    COMPAT32_OWN(5, open, 2, open_file)
    COMPAT32_SAME(6, close, 3, S(0))
    COMPAT32_SAME(8, creat, 85, 0)
    COMPAT32_SAME(9, link, 86, 0)
    COMPAT32_SAME(10, unlink, 87, 0)
    COMPAT32_CONV(11, execve, 59)
    COMPAT32_SAME(12, chdir, 80, 0)
    COMPAT32_SAME(14, mknod, 133, 0)
    COMPAT32_SAME(15, chmod, 90, 0)
    COMPAT32_CONV(19, lseek, 8)
    COMPAT32_SAME(20, getpid, 39, 0)
    COMPAT32_SAME(21, mount, 165, 0)
    COMPAT32_SAME(26, ptrace, 101, S(0) | S(1))
    COMPAT32_SAME(29, pause, 34, 0)
    COMPAT32_SAME(33, access, 21, 0)
    COMPAT32_SAME(36, sync, 162, 0)
    COMPAT32_SAME(37, kill, 62, S(0) | S(1))
    COMPAT32_SAME(38, rename, 82, 0)
    COMPAT32_SAME(39, mkdir, 83, 0)
    COMPAT32_SAME(40, rmdir, 84, 0)
    COMPAT32_SAME(41, dup, 32, S(0))
    COMPAT32_SAME(42, pipe, 22, 0)
    COMPAT32_CONV(43, times, 100)
    COMPAT32_SAME(45, brk, 12, 0)
    COMPAT32_SAME(51, acct, 163, 0)
    COMPAT32_SAME(52, umount2, 166, 0)
    COMPAT32_SAME(54, ioctl, 16, S(0))
    COMPAT32_CONV(55, fcntl, 72)
    COMPAT32_SAME(57, setpgid, 109, S(0) | S(1))
    COMPAT32_SAME(60, umask, 95, 0)
    COMPAT32_SAME(61, chroot, 161, 0)
    COMPAT32_SAME(63, dup2, 33, S(0) | S(1))
    COMPAT32_SAME(64, getppid, 110, 0)
    COMPAT32_SAME(65, getpgrp, 111, 0)
    COMPAT32_SAME(66, setsid, 112, 0)
    COMPAT32_CONV(67, sigaction, 13)
    COMPAT32_CONV(72, sigsuspend, 130)
    COMPAT32_CONV(73, sigpending, 127)
    COMPAT32_SAME(74, sethostname, 170, 0)
    COMPAT32_CONV(75, setrlimit, 160)
    COMPAT32_CONV(77, getrusage, 98)
    COMPAT32_CONV(78, gettimeofday, 96)
    COMPAT32_CONV(79, settimeofday, 164)
    COMPAT32_SAME(83, symlink, 88, 0)
    COMPAT32_SAME(85, readlink, 89, 0)
    COMPAT32_SAME(87, swapon, 167, 0)
    COMPAT32_SAME(88, reboot, 169, S(0) | S(1))
    COMPAT32_SAME(91, munmap, 11, 0)
    COMPAT32_CONV(92, truncate, 76)
    COMPAT32_CONV(93, ftruncate, 77)
    COMPAT32_SAME(94, fchmod, 91, S(0))
    COMPAT32_SAME(96, getpriority, 140, S(1))
    COMPAT32_SAME(97, setpriority, 141, S(1) | S(2))
    COMPAT32_CONV(99, statfs, 137)
    COMPAT32_CONV(100, fstatfs, 138)
    COMPAT32_SAME(103, syslog, 103, 0)
    COMPAT32_CONV(104, setitimer, 38)
    COMPAT32_CONV(105, getitimer, 36)
    COMPAT32_CONV(106, stat, 4)
    COMPAT32_CONV(107, lstat, 6)
    COMPAT32_CONV(108, fstat, 5)
    COMPAT32_SAME(111, vhangup, 153, 0)
    COMPAT32_CONV(114, wait4, 61)
    COMPAT32_SAME(115, swapoff, 168, 0)
    COMPAT32_CONV(116, sysinfo, 99)
    COMPAT32_SAME(118, fsync, 74, S(0))
    COMPAT32_CONV(119, sigreturn, 15)
    COMPAT32_CONV(120, clone, 56)
    COMPAT32_SAME(121, setdomainname, 171, 0)
    COMPAT32_OWN(122, uname, 63, uname)
    COMPAT32_SAME(125, mprotect, 10, 0)
    COMPAT32_CONV(126, sigprocmask, 14)
    COMPAT32_SAME(132, getpgid, 121, S(0))
    COMPAT32_SAME(133, fchdir, 81, S(0))
    COMPAT32_SAME(136, personality, 135, 0)
    COMPAT32_CONV(140, _llseek, 8)
    COMPAT32_CONV(141, getdents, 217)
    COMPAT32_CONV(142, _newselect, 23)
    COMPAT32_SAME(143, flock, 73, S(0))
    COMPAT32_SAME(144, msync, 26, 0)
    COMPAT32_CONV(145, readv, 19)
    COMPAT32_CONV(146, writev, 20)
    COMPAT32_SAME(147, getsid, 124, S(0))
    COMPAT32_SAME(148, fdatasync, 75, S(0))
    COMPAT32_SAME(150, mlock, 149, 0)
    COMPAT32_SAME(151, munlock, 150, 0)
    COMPAT32_SAME(152, mlockall, 151, 0)
    COMPAT32_SAME(153, munlockall, 152, 0)
    COMPAT32_SAME(154, sched_setparam, 142, S(0))
    COMPAT32_SAME(155, sched_getparam, 143, S(0))
    COMPAT32_SAME(156, sched_setscheduler, 144, S(0) | S(1))
    COMPAT32_SAME(157, sched_getscheduler, 145, S(0))
    COMPAT32_SAME(158, sched_yield, 24, 0)
    COMPAT32_SAME(159, sched_get_priority_max, 146, S(0))
    COMPAT32_SAME(160, sched_get_priority_min, 147, S(0))
    COMPAT32_CONV(161, sched_rr_get_interval, 148)
    COMPAT32_CONV(162, nanosleep, 35)
    COMPAT32_SAME(163, mremap, 25, 0)
    COMPAT32_SAME(168, poll, 7, S(2))
    COMPAT32_CONV(172, prctl, 157)
    COMPAT32_CONV(173, rt_sigreturn, 15)
    COMPAT32_CONV(174, rt_sigaction, 13)
    COMPAT32_SAME(175, rt_sigprocmask, 14, S(0))
    COMPAT32_SAME(176, rt_sigpending, 127, 0)
    COMPAT32_CONV(177, rt_sigtimedwait, 128)
    COMPAT32_CONV(178, rt_sigqueueinfo, 129)
    COMPAT32_SAME(179, rt_sigsuspend, 130, 0)
    COMPAT32_CONV(180, pread64, 17)
    COMPAT32_CONV(181, pwrite64, 18)
    COMPAT32_SAME(183, getcwd, 79, 0)
    COMPAT32_SAME(184, capget, 125, 0)
    COMPAT32_SAME(185, capset, 126, 0)
    COMPAT32_CONV(186, sigaltstack, 131)
    COMPAT32_CONV(187, sendfile, 40)
    COMPAT32_SAME(190, vfork, 58, 0)
    COMPAT32_CONV(191, ugetrlimit, 97)
    COMPAT32_CONV(192, mmap2, 9)
    COMPAT32_CONV(193, truncate64, 76)
    COMPAT32_CONV(194, ftruncate64, 77)
    COMPAT32_CONV(195, stat64, 4)
    COMPAT32_CONV(196, lstat64, 6)
    COMPAT32_CONV(197, fstat64, 5)
    COMPAT32_SAME(198, lchown32, 94, 0)
    COMPAT32_SAME(199, getuid32, 102, 0)
    COMPAT32_SAME(200, getgid32, 104, 0)
    COMPAT32_SAME(201, geteuid32, 107, 0)
    COMPAT32_SAME(202, getegid32, 108, 0)
    COMPAT32_SAME(203, setreuid32, 113, 0)
    COMPAT32_SAME(204, setregid32, 114, 0)
    COMPAT32_SAME(205, getgroups32, 115, S(0))
    COMPAT32_SAME(206, setgroups32, 116, S(0))
    COMPAT32_SAME(207, fchown32, 93, S(0))
    COMPAT32_SAME(208, setresuid32, 117, 0)
    COMPAT32_SAME(209, getresuid32, 118, 0)
    COMPAT32_SAME(210, setresgid32, 119, 0)
    COMPAT32_SAME(211, getresgid32, 120, 0)
    COMPAT32_SAME(212, chown32, 92, 0)
    COMPAT32_SAME(213, setuid32, 105, 0)
    COMPAT32_SAME(214, setgid32, 106, 0)
    COMPAT32_SAME(215, setfsuid32, 122, 0)
    COMPAT32_SAME(216, setfsgid32, 123, 0)
    COMPAT32_SAME(217, getdents64, 217, S(0))
    COMPAT32_SAME(218, pivot_root, 155, 0)
    COMPAT32_SAME(219, mincore, 27, 0)
    COMPAT32_SAME(220, madvise, 28, 0)
    COMPAT32_CONV(221, fcntl64, 72)
    COMPAT32_SAME(224, gettid, 186, 0)
    COMPAT32_CONV(225, readahead, 187)
    COMPAT32_SAME(226, setxattr, 188, 0)
    COMPAT32_SAME(227, lsetxattr, 189, 0)
    COMPAT32_SAME(228, fsetxattr, 190, S(0))
    COMPAT32_SAME(229, getxattr, 191, 0)
    COMPAT32_SAME(230, lgetxattr, 192, 0)
    COMPAT32_SAME(231, fgetxattr, 193, S(0))
    COMPAT32_SAME(232, listxattr, 194, 0)
    COMPAT32_SAME(233, llistxattr, 195, 0)
    COMPAT32_SAME(234, flistxattr, 196, S(0))
    COMPAT32_SAME(235, removexattr, 197, 0)
    COMPAT32_SAME(236, lremovexattr, 198, 0)
    COMPAT32_SAME(237, fremovexattr, 199, S(0))
    COMPAT32_SAME(238, tkill, 200, S(0) | S(1))
    COMPAT32_SAME(239, sendfile64, 40, S(0) | S(1))
    COMPAT32_CONV(240, futex, 202)
    COMPAT32_SAME(241, sched_setaffinity, 203, S(0))
    COMPAT32_SAME(242, sched_getaffinity, 204, S(0))
    COMPAT32_SAME(248, exit_group, 231, S(0))
    COMPAT32_SAME(250, epoll_create, 213, S(0))
    COMPAT32_OWN(251, epoll_ctl, 233, epoll_ctl)
    COMPAT32_OWN(252, epoll_wait, 232, epoll_wait)
    COMPAT32_SAME(256, set_tid_address, 218, 0)
    COMPAT32_CONV(257, timer_create, 222)
    COMPAT32_CONV(258, timer_settime, 223)
    COMPAT32_CONV(259, timer_gettime, 224)
    COMPAT32_SAME(260, timer_getoverrun, 225, 0)
    COMPAT32_SAME(261, timer_delete, 226, 0)
    COMPAT32_CONV(262, clock_settime, 227)
    COMPAT32_CONV(263, clock_gettime, 228)
    COMPAT32_CONV(264, clock_getres, 229)
    COMPAT32_CONV(265, clock_nanosleep, 230)
    COMPAT32_CONV(266, statfs64, 137)
    COMPAT32_CONV(267, fstatfs64, 138)
    COMPAT32_SAME(268, tgkill, 234, S(0) | S(1) | S(2))
    COMPAT32_CONV(269, utimes, 235)
    COMPAT32_OWN(270, arm_fadvise64_64, 221, fadvise64_64)
    COMPAT32_CONV(280, waitid, 247)
    COMPAT32_SAME(281, socket, 41, 0)
    COMPAT32_SAME(282, bind, 49, S(0))
    COMPAT32_SAME(283, connect, 42, S(0))
    COMPAT32_SAME(284, listen, 50, S(0) | S(1))
    COMPAT32_SAME(285, accept, 43, S(0))
    COMPAT32_SAME(286, getsockname, 51, S(0))
    COMPAT32_SAME(287, getpeername, 52, S(0))
    COMPAT32_SAME(288, socketpair, 53, 0)
    COMPAT32_OWN(289, send, 44, send_message)
    COMPAT32_SAME(290, sendto, 44, S(0))
    COMPAT32_OWN(291, recv, 45, send_message)
    COMPAT32_SAME(292, recvfrom, 45, S(0))
    COMPAT32_SAME(293, shutdown, 48, S(0))
    COMPAT32_CONV(294, setsockopt, 54)
    COMPAT32_CONV(295, getsockopt, 55)
    COMPAT32_CONV(296, sendmsg, 46)
    COMPAT32_CONV(297, recvmsg, 47)
    COMPAT32_SAME(298, semop, 65, S(0))
    COMPAT32_SAME(299, semget, 64, S(0) | S(1))
    COMPAT32_CONV(300, semctl, 66)
    COMPAT32_CONV(301, msgsnd, 69)
    COMPAT32_CONV(302, msgrcv, 70)
    COMPAT32_SAME(303, msgget, 68, S(0) | S(1))
    COMPAT32_CONV(304, msgctl, 71)
    COMPAT32_SAME(305, shmat, 30, S(0))
    COMPAT32_SAME(306, shmdt, 67, 0)
    COMPAT32_SAME(307, shmget, 29, S(0) | S(2))
    COMPAT32_CONV(308, shmctl, 31)
    COMPAT32_CONV(312, semtimedop, 220)
    COMPAT32_SAME(314, ioprio_set, 251, 0)
    COMPAT32_SAME(315, ioprio_get, 252, 0)
    COMPAT32_SAME(316, inotify_init, 253, 0)
    COMPAT32_SAME(317, inotify_add_watch, 254, S(0))
    COMPAT32_SAME(318, inotify_rm_watch, 255, S(0) | S(1))
    COMPAT32_OWN(322, openat, 257, openat_file)
    COMPAT32_SAME(323, mkdirat, 258, S(0))
    COMPAT32_SAME(324, mknodat, 259, S(0))
    COMPAT32_SAME(325, fchownat, 260, S(0))
    COMPAT32_CONV(326, futimesat, 261)
    COMPAT32_CONV(327, fstatat64, 262)
    COMPAT32_SAME(328, unlinkat, 263, S(0))
    COMPAT32_SAME(329, renameat, 264, S(0) | S(2))
    COMPAT32_SAME(330, linkat, 265, S(0) | S(2))
    COMPAT32_SAME(331, symlinkat, 266, S(1))
    COMPAT32_SAME(332, readlinkat, 267, S(0))
    COMPAT32_SAME(333, fchmodat, 268, S(0))
    COMPAT32_SAME(334, faccessat, 269, S(0))
    COMPAT32_CONV(335, pselect6, 270)
    COMPAT32_CONV(336, ppoll, 271)
    COMPAT32_SAME(337, unshare, 272, 0)
    COMPAT32_SAME(338, set_robust_list, 273, 0)
    COMPAT32_SAME(339, get_robust_list, 274, S(0))
    COMPAT32_SAME(340, splice, 275, S(0) | S(2))
    COMPAT32_OWN(341, arm_sync_file_range, 277, sync_file_range2)
    COMPAT32_SAME(342, tee, 276, S(0) | S(1))
    COMPAT32_CONV(343, vmsplice, 278)
    COMPAT32_SAME(345, getcpu, 309, 0)
    COMPAT32_OWN(346, epoll_pwait, 281, epoll_wait)
    COMPAT32_CONV(348, utimensat, 280)
    COMPAT32_SAME(349, signalfd, 282, S(0))
    COMPAT32_SAME(350, timerfd_create, 283, 0)
    COMPAT32_SAME(351, eventfd, 284, 0)
    COMPAT32_CONV(352, fallocate, 285)
    COMPAT32_CONV(353, timerfd_settime, 286)
    COMPAT32_CONV(354, timerfd_gettime, 287)
    COMPAT32_SAME(355, signalfd4, 289, S(0))
    COMPAT32_SAME(356, eventfd2, 290, 0)
    COMPAT32_SAME(357, epoll_create1, 291, 0)
    COMPAT32_SAME(358, dup3, 292, S(0) | S(1))
    COMPAT32_OWN(359, pipe2, 293, pipe2)
    COMPAT32_SAME(360, inotify_init1, 294, 0)
    COMPAT32_CONV(361, preadv, 295)
    COMPAT32_CONV(362, pwritev, 296)
    COMPAT32_CONV(363, rt_tgsigqueueinfo, 297)
    COMPAT32_SAME(364, perf_event_open, 298, S(1) | S(2) | S(3))
    COMPAT32_CONV(365, recvmmsg, 299)
    COMPAT32_SAME(366, accept4, 288, S(0))
    COMPAT32_SAME(369, prlimit64, 302, S(0))
    COMPAT32_SAME(373, syncfs, 306, S(0))
    COMPAT32_CONV(374, sendmmsg, 307)
    COMPAT32_SAME(375, setns, 308, S(0))
    COMPAT32_CONV(376, process_vm_readv, 310)
    COMPAT32_CONV(377, process_vm_writev, 311)
    COMPAT32_SAME(378, kcmp, 312, S(0) | S(1))
    COMPAT32_SAME(380, sched_setattr, 314, S(0))
    COMPAT32_SAME(381, sched_getattr, 315, S(0))
    COMPAT32_SAME(382, renameat2, 316, S(0) | S(2))
    COMPAT32_CONV(383, seccomp, 317)
    COMPAT32_SAME(384, getrandom, 318, 0)
    COMPAT32_SAME(385, memfd_create, 319, 0)
    COMPAT32_CONV(387, execveat, 322)
    COMPAT32_SAME(389, membarrier, 324, 0)
    COMPAT32_SAME(390, mlock2, 325, 0)
    COMPAT32_SAME(391, copy_file_range, 326, S(0) | S(2))
    COMPAT32_CONV(392, preadv2, 327)
    COMPAT32_CONV(393, pwritev2, 328)
    COMPAT32_SAME(397, statx, 332, S(0))
    COMPAT32_SAME(398, rseq, 334, 0)
    COMPAT32_SAME(403, clock_gettime64, 228, 0)
    COMPAT32_SAME(404, clock_settime64, 227, 0)
    COMPAT32_SAME(406, clock_getres_time64, 229, 0)
    COMPAT32_SAME(407, clock_nanosleep_time64, 230, 0)
    COMPAT32_SAME(408, timer_gettime64, 224, 0)
    COMPAT32_SAME(409, timer_settime64, 223, 0)
    COMPAT32_SAME(410, timerfd_gettime64, 287, S(0))
    COMPAT32_SAME(411, timerfd_settime64, 286, S(0))
    COMPAT32_SAME(412, utimensat_time64, 280, S(0))
    COMPAT32_CONV(413, pselect6_time64, 270)
    COMPAT32_SAME(414, ppoll_time64, 271, 0)
    COMPAT32_CONV(417, recvmmsg_time64, 299)
    COMPAT32_SAME(420, semtimedop_time64, 220, S(0))
    COMPAT32_CONV(421, rt_sigtimedwait_time64, 128)
    COMPAT32_CONV(422, futex_time64, 202)
    COMPAT32_SAME(423, sched_rr_get_interval_time64, 148, S(0))
    COMPAT32_CONV(424, pidfd_send_signal, 424)
    COMPAT32_SAME(425, io_uring_setup, 425, 0)
    COMPAT32_SAME(434, pidfd_open, 434, S(0))
    COMPAT32_SAME(435, clone3, 435, 0)
    COMPAT32_SAME(436, close_range, 436, 0)
    COMPAT32_OWN(437, openat2, 437, openat2_file)
    COMPAT32_SAME(438, pidfd_getfd, 438, S(0) | S(1))
    COMPAT32_SAME(439, faccessat2, 439, S(0))
    COMPAT32_OWN(441, epoll_pwait2, 441, epoll_wait)
    COMPAT32_SAME(452, fchmodat2, 452, S(0))
};

// __ARM_NR_*, from 0x0f0001, under the lock class of arch_prctl. breakpoint (1), usr26 (3) and
// usr32 (4) are not here: Linux's arm64 kernel does not answer them either.
enum { PRIVATE_FIRST = 0x0f0001 };
static const Compat32Entry arm_private_calls[] = {
    COMPAT32_OWN(0x0f0002 - PRIVATE_FIRST, cacheflush, 158, cacheflush)
    COMPAT32_OWN(0x0f0005 - PRIVATE_FIRST, set_tls, 158, set_tls)
    COMPAT32_OWN(0x0f0006 - PRIVATE_FIRST, get_tls, 158, get_tls)
};

const KernelCompat32 kernel_compat32_arm = {
    .calls = arm_calls, .private_calls = arm_private_calls, .private_first = PRIVATE_FIRST,
    .private_count = sizeof(arm_private_calls) / sizeof(arm_private_calls[0]), .aligned = 1, .open_flags = GUEST_ARM,
};
