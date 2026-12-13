// Single Source of Truth for VMIA Linux Worker seccomp-bpf Policy
// (Pure Additive Allowlist + Parameter-Filtered Graylist + Default SECCOMP_RET_KILL_PROCESS).
//
// Included directly by BOTH:
//   1. Production code: runtime/host/linux/syscall_filter.c
//   2. Formal verification: tests/security/cbmc_seccomp_bpf.c & cbmc_seccomp_bpf_arm64.c
// so the CBMC formal proofs verify the EXACT production tables, graylist guards, and BST emitter
// with zero hand-copied drift.
#pragma once

#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t lo, hi;
} VmiaSyscallRange;

// Sorts, deduplicates, and merges `allowed[0..count-1]` (all < 512) into sorted disjoint intervals
// in O(count + 512) linear time (zero nested loops, instant for both runtime and CBMC).
static inline size_t vmia_bpf_merge_ranges(const uint32_t *allowed, size_t count, VmiaSyscallRange *out,
                                           size_t out_cap) {
    uint8_t present[512] = {0};
    for (size_t i = 0; i < count; ++i) {
        if (allowed[i] >= 512u) return 0;
        present[allowed[i]] = 1;
    }
    size_t rcount = 0;
    int in_run = 0;
    for (uint32_t nr = 0; nr < 512u; ++nr) {
        if (present[nr]) {
            if (!in_run) {
                if (rcount >= out_cap) return 0;
                out[rcount++] = (VmiaSyscallRange){nr, nr};
                in_run = 1;
            } else {
                out[rcount - 1].hi = nr;
            }
        } else {
            in_run = 0;
        }
    }
    return rcount;
}

// Emits a binary-search-tree cBPF allowlist over sorted disjoint `ranges[lo..hi]` (inclusive).
// Default action for any syscall not in `ranges` is unconditionally SECCOMP_RET_KILL_PROCESS.
static inline int vmia_bpf_emit_allow_bst(struct sock_filter *out, size_t cap, size_t *pos,
                                          const VmiaSyscallRange *ranges, size_t lo, size_t hi) {
    size_t count = hi - lo + 1;
    if (count == 1) {
        const VmiaSyscallRange r = ranges[lo];
        if (r.lo == r.hi) {
            if (*pos + 3 > cap) return -1;
            out[(*pos)++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, r.lo, 0, 1);
            out[(*pos)++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
            out[(*pos)++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
        } else {
            if (*pos + 4 > cap) return -1;
            out[(*pos)++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, r.lo, 0, 2);
            out[(*pos)++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, r.hi, 1, 0);
            out[(*pos)++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
            out[(*pos)++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
        }
        return 0;
    }
    size_t mid = lo + count / 2;
    if (*pos + 1 > cap) return -1;
    size_t branch_idx = (*pos)++;
    size_t left_start = *pos;
    if (vmia_bpf_emit_allow_bst(out, cap, pos, ranges, lo, mid - 1)) return -1;
    size_t left_len = *pos - left_start;
    if (left_len > 255) return -1;
    out[branch_idx] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, ranges[mid].lo, (uint8_t)left_len, 0);
    return vmia_bpf_emit_allow_bst(out, cap, pos, ranges, mid, hi);
}

// Emits graylist parameter guards (requires A == seccomp_data.nr on entry; preserves A == nr on exit):
//   - ioctl(fd, cmd, ...): deny TIOCSTI (0x5412) & TIOCLINUX (0x541c) -> EPERM (CVE-2017-5226)
//   - if restrict_signals:
//       * kill(pid, sig): allow ONLY sig == 0 or SIGCHLD (17), else EPERM
//       * tgkill(tgid, tid, sig): allow ONLY SIGCHLD (17), else EPERM
//       * rt_tgsigqueueinfo(tgid, tid, sig, info): allow ONLY SIGWINCH (28 = LINUX_KICK_SIGNAL), else EPERM
//       * pidfd_send_signal(pidfd, sig, info, flags): allow ONLY pidfd == PIDFD_SELF_THREAD, else EPERM.
//         The one way a caged worker signals itself, which it must to end by its host's default
//         action or stop as a job (host/linux/signals.c, linux_signals_raise_self): cBPF cannot
//         tell a tgkill to the caller from one to another process (the filter is inherited across
//         fork, so no pid is a constant), but this target is a constant. A kernel without the
//         sentinel answers EBADF, which signals nobody.
//   - clone3: return ENOSYS so glibc falls back to clone.
//   - userfaultfd: return ENOSYS, as a host with vm.unprivileged_userfaultfd=0 refuses it, so a lazy
//     restore takes its fault-driven path (host/posix/snapshot_lazy.c) instead of the process being
//     killed. It stays off the allowlist: it is a common primitive of kernel exploits.
// The thread that makes the call, as pidfd_send_signal's first argument (Linux's PIDFD_SELF_THREAD,
// <linux/pidfd.h>; spelled out, as the C libraries' headers do not all have it).
#define VMIA_PIDFD_SELF_THREAD (-10000)
_Static_assert(__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__, "the filter reads 64-bit arguments as two little-endian words");

static inline int vmia_bpf_emit_graylist(struct sock_filter *filter, size_t cap, size_t *pos, int restrict_signals) {
    size_t n = *pos;
    if (n + 40 > cap) return -1;
#ifdef SYS_ioctl
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_ioctl, 0, 5);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]));
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x5412u /* TIOCSTI */, 1, 0);
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x541cu /* TIOCLINUX */, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#endif
    if (restrict_signals) {
#ifdef SYS_kill
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_kill, 0, 5);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]));
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0u, 2, 0);
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17u /* SIGCHLD */, 1, 0);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#endif
#ifdef SYS_tgkill
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_tgkill, 0, 4);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]));
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17u /* SIGCHLD */, 1, 0);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#endif
#ifdef SYS_rt_tgsigqueueinfo
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_rt_tgsigqueueinfo, 0, 4);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]));
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 28u /* SIGWINCH */, 1, 0);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#endif
#ifdef SYS_pidfd_send_signal
        // args[0] is 64 bits wide: its low word, then its high word (little-endian hosts alone).
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_pidfd_send_signal, 0, 6);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]));
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)VMIA_PIDFD_SELF_THREAD, 0, 3);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]) + 4);
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0xffffffffu, 0, 1);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
#endif
    }
#ifdef SYS_clone3
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS);
#endif
#ifdef SYS_userfaultfd
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_userfaultfd, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS);
#endif
    *pos = n;
    return 0;
}

// Pure Additive Minimal Worker Allowlist (built from 0, default SECCOMP_RET_KILL_PROCESS).
// Explicitly EXCLUDES: socket, open/openat/openat2/stat/unlink/rename/..., fchmod/fchown/f*xattr,
// pidfd_getfd, pidfd_send_signal, tkill, seccomp, sync, mlock, setpgid/setsid,
// sched_set*, setpriority, setrlimit, execve/execveat, ptrace, bpf, io_uring, mount, unshare.
static inline size_t vmia_worker_allowlist(uint32_t *out, size_t cap, int landlock_fs) {
    static const uint32_t base[] = {
        // 1. Thread/process lifecycle, sync, signals (graylist guards kill/tgkill/rt_tgsigqueueinfo)
#ifdef SYS_clone
        SYS_clone,
#endif
#ifdef SYS_fork
        SYS_fork,
#endif
#ifdef SYS_vfork
        SYS_vfork,
#endif
#ifdef SYS_exit
        SYS_exit,
#endif
#ifdef SYS_exit_group
        SYS_exit_group,
#endif
#ifdef SYS_wait4
        SYS_wait4,
#endif
#ifdef SYS_waitid
        SYS_waitid,
#endif
#ifdef SYS_getpid
        SYS_getpid,
#endif
#ifdef SYS_getppid
        SYS_getppid,
#endif
#ifdef SYS_gettid
        SYS_gettid,
#endif
#ifdef SYS_getuid
        SYS_getuid,
#endif
#ifdef SYS_geteuid
        SYS_geteuid,
#endif
#ifdef SYS_getgid
        SYS_getgid,
#endif
#ifdef SYS_getegid
        SYS_getegid,
#endif
#ifdef SYS_getgroups
        SYS_getgroups,
#endif
#ifdef SYS_set_tid_address
        SYS_set_tid_address,
#endif
#ifdef SYS_set_robust_list
        SYS_set_robust_list,
#endif
#ifdef SYS_futex
        SYS_futex,
#endif
#ifdef SYS_rseq
        SYS_rseq,
#endif
#ifdef SYS_membarrier
        SYS_membarrier,
#endif
#ifdef SYS_sched_yield
        SYS_sched_yield,
#endif
#ifdef SYS_sched_getaffinity
        SYS_sched_getaffinity,
#endif
#ifdef SYS_prctl
        SYS_prctl,
#endif
#ifdef SYS_prlimit64
        SYS_prlimit64,
#endif
#ifdef SYS_getrlimit
        SYS_getrlimit,
#endif
#ifdef SYS_getrusage
        SYS_getrusage,
#endif
#ifdef SYS_arch_prctl
        SYS_arch_prctl,
#endif
#ifdef SYS_rt_sigaction
        SYS_rt_sigaction,
#endif
#ifdef SYS_rt_sigprocmask
        SYS_rt_sigprocmask,
#endif
#ifdef SYS_rt_sigreturn
        SYS_rt_sigreturn,
#endif
        // The kernel goes on with a sleep or a wait a stop interrupted (SIGSTOP and SIGCONT, a
        // debugger attaching) through restart_syscall: without it ^Z then fg kills the process.
#ifdef SYS_restart_syscall
        SYS_restart_syscall,
#endif
#ifdef SYS_rt_sigpending
        SYS_rt_sigpending,
#endif
#ifdef SYS_rt_sigsuspend
        SYS_rt_sigsuspend,
#endif
#ifdef SYS_rt_sigtimedwait
        SYS_rt_sigtimedwait,
#endif
#ifdef SYS_rt_tgsigqueueinfo
        SYS_rt_tgsigqueueinfo,
#endif
#ifdef SYS_sigaltstack
        SYS_sigaltstack,
#endif
#ifdef SYS_tgkill
        SYS_tgkill,
#endif
#ifdef SYS_kill
        SYS_kill,
#endif
#ifdef SYS_pidfd_open
        SYS_pidfd_open,
#endif
        // 2. Memory management
#ifdef SYS_mmap
        SYS_mmap,
#endif
#ifdef SYS_munmap
        SYS_munmap,
#endif
#ifdef SYS_mprotect
        SYS_mprotect,
#endif
#ifdef SYS_mremap
        SYS_mremap,
#endif
#ifdef SYS_madvise
        SYS_madvise,
#endif
#ifdef SYS_brk
        SYS_brk,
#endif
#ifdef SYS_memfd_create
        SYS_memfd_create,
#endif
#ifdef SYS_msync
        SYS_msync,
#endif
        // 3. Already-open fd data plane (zero path-opening syscalls unless landlock_fs == 1)
#ifdef SYS_read
        SYS_read,
#endif
#ifdef SYS_write
        SYS_write,
#endif
#ifdef SYS_pread64
        SYS_pread64,
#endif
#ifdef SYS_pwrite64
        SYS_pwrite64,
#endif
#ifdef SYS_readv
        SYS_readv,
#endif
#ifdef SYS_writev
        SYS_writev,
#endif
#ifdef SYS_preadv
        SYS_preadv,
#endif
#ifdef SYS_pwritev
        SYS_pwritev,
#endif
#ifdef SYS_preadv2
        SYS_preadv2,
#endif
#ifdef SYS_pwritev2
        SYS_pwritev2,
#endif
#ifdef SYS_lseek
        SYS_lseek,
#endif
#ifdef SYS_close
        SYS_close,
#endif
#ifdef SYS_close_range
        SYS_close_range,
#endif
#ifdef SYS_dup
        SYS_dup,
#endif
#ifdef SYS_dup2
        SYS_dup2,
#endif
#ifdef SYS_dup3
        SYS_dup3,
#endif
#ifdef SYS_fcntl
        SYS_fcntl,
#endif
#ifdef SYS_ioctl
        SYS_ioctl,
#endif
#ifdef SYS_flock
        SYS_flock,
#endif
#ifdef SYS_fsync
        SYS_fsync,
#endif
#ifdef SYS_fdatasync
        SYS_fdatasync,
#endif
#ifdef SYS_ftruncate
        SYS_ftruncate,
#endif
#ifdef SYS_fallocate
        SYS_fallocate,
#endif
#ifdef SYS_sendfile
        SYS_sendfile,
#endif
#ifdef SYS_copy_file_range
        SYS_copy_file_range,
#endif
#ifdef SYS_splice
        SYS_splice,
#endif
#ifdef SYS_fstat
        SYS_fstat,
#endif
#ifdef SYS_fstatfs
        SYS_fstatfs,
#endif
#ifdef SYS_getdents64
        SYS_getdents64,
#endif
#ifdef SYS_umask
        SYS_umask,
#endif
        // 4. Pipes, event/epoll/poll, timers, clocks, random, info
#ifdef SYS_pipe
        SYS_pipe,
#endif
#ifdef SYS_pipe2
        SYS_pipe2,
#endif
#ifdef SYS_eventfd
        SYS_eventfd,
#endif
#ifdef SYS_eventfd2
        SYS_eventfd2,
#endif
#ifdef SYS_epoll_create
        SYS_epoll_create,
#endif
#ifdef SYS_epoll_create1
        SYS_epoll_create1,
#endif
#ifdef SYS_epoll_ctl
        SYS_epoll_ctl,
#endif
#ifdef SYS_epoll_wait
        SYS_epoll_wait,
#endif
#ifdef SYS_epoll_pwait
        SYS_epoll_pwait,
#endif
#ifdef SYS_epoll_pwait2
        SYS_epoll_pwait2,
#endif
#ifdef SYS_poll
        SYS_poll,
#endif
#ifdef SYS_ppoll
        SYS_ppoll,
#endif
#ifdef SYS_select
        SYS_select,
#endif
#ifdef SYS_pselect6
        SYS_pselect6,
#endif
#ifdef SYS_timerfd_create
        SYS_timerfd_create,
#endif
#ifdef SYS_timerfd_settime
        SYS_timerfd_settime,
#endif
#ifdef SYS_timerfd_gettime
        SYS_timerfd_gettime,
#endif
#ifdef SYS_clock_gettime
        SYS_clock_gettime,
#endif
#ifdef SYS_clock_getres
        SYS_clock_getres,
#endif
#ifdef SYS_clock_nanosleep
        SYS_clock_nanosleep,
#endif
#ifdef SYS_nanosleep
        SYS_nanosleep,
#endif
#ifdef SYS_pause
        SYS_pause,
#endif
#ifdef SYS_gettimeofday
        SYS_gettimeofday,
#endif
#ifdef SYS_time
        SYS_time,
#endif
#ifdef SYS_getrandom
        SYS_getrandom,
#endif
#ifdef SYS_uname
        SYS_uname,
#endif
#ifdef SYS_sysinfo
        SYS_sysinfo,
#endif
        // 5. Already-open sockets + unnamed socketpair ONLY (NO SYS_socket!)
#ifdef SYS_socketpair
        SYS_socketpair,
#endif
#ifdef SYS_bind
        SYS_bind,
#endif
#ifdef SYS_listen
        SYS_listen,
#endif
#ifdef SYS_accept
        SYS_accept,
#endif
#ifdef SYS_accept4
        SYS_accept4,
#endif
#ifdef SYS_connect
        SYS_connect,
#endif
#ifdef SYS_getsockname
        SYS_getsockname,
#endif
#ifdef SYS_getpeername
        SYS_getpeername,
#endif
#ifdef SYS_sendto
        SYS_sendto,
#endif
#ifdef SYS_recvfrom
        SYS_recvfrom,
#endif
#ifdef SYS_sendmsg
        SYS_sendmsg,
#endif
#ifdef SYS_recvmsg
        SYS_recvmsg,
#endif
#ifdef SYS_sendmmsg
        SYS_sendmmsg,
#endif
#ifdef SYS_recvmmsg
        SYS_recvmmsg,
#endif
#ifdef SYS_shutdown
        SYS_shutdown,
#endif
#ifdef SYS_setsockopt
        SYS_setsockopt,
#endif
#ifdef SYS_getsockopt
        SYS_getsockopt,
#endif
    };
    static const uint32_t ll_fs[] = {
        // 6. Optional Linux 5.13+ Landlock-confined filesystem syscalls (0 IPC; still NO SYS_socket!)
#ifdef SYS_open
        SYS_open,
#endif
#ifdef SYS_openat
        SYS_openat,
#endif
#ifdef SYS_openat2
        SYS_openat2,
#endif
#ifdef SYS_newfstatat
        SYS_newfstatat,
#endif
#ifdef SYS_readlink
        SYS_readlink,
#endif
#ifdef SYS_readlinkat
        SYS_readlinkat,
#endif
#ifdef SYS_mkdirat
        SYS_mkdirat,
#endif
#ifdef SYS_mknodat
        SYS_mknodat,
#endif
#ifdef SYS_unlinkat
        SYS_unlinkat,
#endif
        // Both fchmodat and libc's no-follow fchmodat2 go through BIO_FCHMODAT.
#ifdef SYS_utimensat
        SYS_utimensat,
#endif
#ifdef SYS_symlinkat
        SYS_symlinkat,
#endif
#ifdef SYS_renameat
        SYS_renameat,
#endif
#ifdef SYS_renameat2
        SYS_renameat2,
#endif
#ifdef SYS_linkat
        SYS_linkat,
#endif
    };
    size_t n = 0;
    size_t base_n = sizeof(base) / sizeof(base[0]);
    for (size_t i = 0; i < base_n && n < cap; ++i) out[n++] = base[i];
    if (landlock_fs) {
        size_t ll_n = sizeof(ll_fs) / sizeof(ll_fs[0]);
        for (size_t i = 0; i < ll_n && n < cap; ++i) out[n++] = ll_fs[i];
    }
    return n;
}
