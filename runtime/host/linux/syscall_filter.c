// The Linux worker's system call filter (host/linux/syscall_filter.h).
//
// Only the architecture is checked, and the x32 bit: a filter that allows each system call by
// number would have to follow every host library the worker links and every path of core/, and a
// call missing from it would kill a guest that did nothing wrong. The engines' isolation
// (runtime/refactor/05-engine.md, "Isolation") is what keeps guest code from making host system
// calls at all; this filter takes away the host kernel's entries that the worker never uses, which
// are the ones a guest that escaped translation would reach first.

#include "syscall_filter.h"

#include "core/mm/mm.h"
#include "core/util/debug_options.h"

#if !defined(__aarch64__)
#include <cpuid.h>
#endif
#include <errno.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <unistd.h>

#ifndef __X32_SYSCALL_BIT
#define __X32_SYSCALL_BIT 0x40000000
#endif

static int rosetta_has_no_seccomp(int error) {
#if defined(__aarch64__)
    (void)error;
    return 0;
#else
    if (error != EINVAL && error != ENOSYS) return 0;
    // Rosetta reports GenuineIntel in leaf 0 and starts its processor brand with VirtualApple.
    unsigned brand[4];
    if (!__get_cpuid(0x80000002u, &brand[0], &brand[1], &brand[2], &brand[3]) ||
        memcmp(brand, "VirtualApple", sizeof("VirtualApple") - 1))
        return 0;
    // EINVAL can also reject a filter's contents. Check an operation with no filter program.
    unsigned action = SECCOMP_RET_ALLOW;
    return syscall(SYS_seccomp, SECCOMP_GET_ACTION_AVAIL, 0, &action) < 0 &&
           (errno == EINVAL || errno == ENOSYS);
#endif
}

const DebugOptionInfo linux_syscall_filter_debug_options[] = {
    {"no-seccomp", NULL, "run without the workers' system call filter, for tools that need the calls it denies"},
    {NULL, NULL, NULL},
};

typedef struct {
    uint32_t lo, hi;
} SyscallRange;

// Emits a BPF binary-search tree over sorted disjoint `ranges[lo..hi]` (inclusive) into
// `out[*pos..]`, returning SECCOMP_RET_ALLOW if A is in any [r.lo, r.hi] and
// SECCOMP_RET_KILL_PROCESS otherwise. Returns 0 on success, -1 on overflow.
static int emit_allow_bst(struct sock_filter *out, size_t cap, size_t *pos, const SyscallRange *ranges, size_t lo,
                          size_t hi) {
    size_t count = hi - lo + 1;
    if (count == 1) {
        const SyscallRange r = ranges[lo];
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
    if (emit_allow_bst(out, cap, pos, ranges, lo, mid - 1)) return -1;
    size_t left_len = *pos - left_start;
    if (left_len > 255) return -1;
    out[branch_idx] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, ranges[mid].lo, (unsigned char)left_len, 0);
    return emit_allow_bst(out, cap, pos, ranges, mid, hi);
}

static int install_allowlist(uint32_t *allowed, size_t allowed_count, int restrict_signals) {
    // Sort and deduplicate `allowed` for binary-search BPF emission.
    for (size_t i = 1; i < allowed_count; ++i) {
        uint32_t v = allowed[i];
        size_t j = i;
        while (j > 0 && allowed[j - 1] > v) {
            allowed[j] = allowed[j - 1];
            --j;
        }
        allowed[j] = v;
    }
    SyscallRange ranges[256];
    size_t rcount = 0;
    for (size_t i = 0; i < allowed_count; ++i) {
        if (rcount && allowed[i] <= ranges[rcount - 1].hi + 1) {
            if (allowed[i] > ranges[rcount - 1].hi) ranges[rcount - 1].hi = allowed[i];
        } else {
            ranges[rcount++] = (SyscallRange){allowed[i], allowed[i]};
        }
    }

    enum { MAX_FILTER = 512 };
    struct sock_filter filter[MAX_FILTER];
    size_t n = 0;

    // 1. Architecture check (and x32 rejection on x86-64).
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
#if defined(__aarch64__)
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#else
    // int 0x80 and sysenter enter the kernel with AUDIT_ARCH_I386.
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    // The x32 ABI's numbers have AUDIT_ARCH_X86_64 too.
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, __X32_SYSCALL_BIT, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    // 2. Optional (--debug shadow-hybrid): trap any syscall executed below MM_ARENA_END
    // (guest native pages) as SIGSYS before applying the host-domain allowlist.
    if (debug_option("shadow-hybrid")) {
        filter[n++] =
            (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4);
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(MM_ARENA_END >> 32), 1, 0);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
    }
#endif
    // 3. Host-domain binary-search allowlist (default KILL).
    // Block TIOCSTI (0x5412) and TIOCLINUX (0x541c) on ioctl(2) to prevent host TTY keystroke
    // injection escapes (CVE-2017-5226) on Linux < 6.2 when inheriting a controlling terminal.
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#ifdef SYS_ioctl
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_ioctl, 0, 5);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]));
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x5412u /* TIOCSTI */, 1, 0);
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0x541cu /* TIOCLINUX */, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#endif
    // When running inside the worker cage, block ALL fatal/stop host signals (POSIX default Term/
    // Core/Stop) so a compromised worker cannot kill/stop other same-UID host processes without a
    // PID namespace. Every permitted signal (0, SIGCHLD=17, SIGWINCH=28) has POSIX default Ign:
    //   - kill(pid, sig): allow ONLY sig == 0 (liveness) or SIGCHLD (17), else EPERM
    //   - tgkill(tgid, tid, sig): allow ONLY SIGCHLD (17), else EPERM
    //   - rt_tgsigqueueinfo(tgid, tid, sig, info): allow ONLY SIGWINCH (28 = LINUX_KICK_SIGNAL), else EPERM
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
    }
    // Return ENOSYS for clone3 so glibc builds (CC=cc) cleanly fall back to clone.
#ifdef SYS_clone3
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_clone3, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | ENOSYS);
#endif
    if (emit_allow_bst(filter, MAX_FILTER, &n, ranges, 0, rcount - 1)) {
        errno = EOVERFLOW;
        return -1;
    }

    struct sock_fprog program = {.len = (unsigned short)n, .filter = filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) return -1;
    long result = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program);
    if (result > 0) {
        errno = EAGAIN;
        return -1;
    }
    if (!result) return 0;
    int error = errno;
    if (rosetta_has_no_seccomp(error)) {
        fputs("vmia: Rosetta does not support seccomp, running without the worker's system call filter\n",
              stderr);
        return 0;
    }
    errno = error;
    return -1;
}

int linux_syscall_filter_install(void) {
    if (debug_option("no-seccomp")) return 0;
    // Strict host-domain syscall allowlist (default SECCOMP_RET_KILL_PROCESS) for Linux 3.5+
    // non-privileged workers and broker. Any syscall not listed here — including all host-escape
    // syscalls (execve/execveat/ptrace/bpf/io_uring/mount/unshare/...) and any future kernel
    // syscall numbers — is killed immediately. Placed AFTER the shadow-hybrid RIP < MM_ARENA_END
    // trap so guest-domain syscalls still trap via SIGSYS into vmia's kernel.
    uint32_t allowed[] = {
        // Process / thread lifecycle, sync, scheduling, signals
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
#ifdef SYS_getpgid
        SYS_getpgid,
#endif
#ifdef SYS_getpgrp
        SYS_getpgrp,
#endif
#ifdef SYS_getsid
        SYS_getsid,
#endif
#ifdef SYS_setpgid
        SYS_setpgid,
#endif
#ifdef SYS_setsid
        SYS_setsid,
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
#ifdef SYS_sched_setaffinity
        SYS_sched_setaffinity,
#endif
#ifdef SYS_sched_getparam
        SYS_sched_getparam,
#endif
#ifdef SYS_sched_setparam
        SYS_sched_setparam,
#endif
#ifdef SYS_sched_getscheduler
        SYS_sched_getscheduler,
#endif
#ifdef SYS_sched_setscheduler
        SYS_sched_setscheduler,
#endif
#ifdef SYS_sched_get_priority_max
        SYS_sched_get_priority_max,
#endif
#ifdef SYS_sched_get_priority_min
        SYS_sched_get_priority_min,
#endif
#ifdef SYS_getpriority
        SYS_getpriority,
#endif
#ifdef SYS_setpriority
        SYS_setpriority,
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
#ifdef SYS_setrlimit
        SYS_setrlimit,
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
        // Memory management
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
#ifdef SYS_mlock
        SYS_mlock,
#endif
#ifdef SYS_munlock
        SYS_munlock,
#endif
#ifdef SYS_mincore
        SYS_mincore,
#endif
        // Filesystem & descriptor I/O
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
#ifdef SYS_sync
        SYS_sync,
#endif
#ifdef SYS_syncfs
        SYS_syncfs,
#endif
#ifdef SYS_ftruncate
        SYS_ftruncate,
#endif
#ifdef SYS_truncate
        SYS_truncate,
#endif
#ifdef SYS_fallocate
        SYS_fallocate,
#endif
#ifdef SYS_fadvise64
        SYS_fadvise64,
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
#ifdef SYS_open
        SYS_open,
#endif
#ifdef SYS_openat
        SYS_openat,
#endif
#ifdef SYS_openat2
        SYS_openat2,
#endif
#ifdef SYS_stat
        SYS_stat,
#endif
#ifdef SYS_fstat
        SYS_fstat,
#endif
#ifdef SYS_lstat
        SYS_lstat,
#endif
#ifdef SYS_newfstatat
        SYS_newfstatat,
#endif
#ifdef SYS_statx
        SYS_statx,
#endif
#ifdef SYS_statfs
        SYS_statfs,
#endif
#ifdef SYS_fstatfs
        SYS_fstatfs,
#endif
#ifdef SYS_access
        SYS_access,
#endif
#ifdef SYS_faccessat
        SYS_faccessat,
#endif
#ifdef SYS_faccessat2
        SYS_faccessat2,
#endif
#ifdef SYS_getdents64
        SYS_getdents64,
#endif
#ifdef SYS_readlink
        SYS_readlink,
#endif
#ifdef SYS_readlinkat
        SYS_readlinkat,
#endif
#ifdef SYS_getcwd
        SYS_getcwd,
#endif
#ifdef SYS_chdir
        SYS_chdir,
#endif
#ifdef SYS_fchdir
        SYS_fchdir,
#endif
#ifdef SYS_umask
        SYS_umask,
#endif
#ifdef SYS_mkdir
        SYS_mkdir,
#endif
#ifdef SYS_mkdirat
        SYS_mkdirat,
#endif
#ifdef SYS_unlink
        SYS_unlink,
#endif
#ifdef SYS_unlinkat
        SYS_unlinkat,
#endif
#ifdef SYS_rmdir
        SYS_rmdir,
#endif
#ifdef SYS_rename
        SYS_rename,
#endif
#ifdef SYS_renameat
        SYS_renameat,
#endif
#ifdef SYS_renameat2
        SYS_renameat2,
#endif
#ifdef SYS_link
        SYS_link,
#endif
#ifdef SYS_linkat
        SYS_linkat,
#endif
#ifdef SYS_symlink
        SYS_symlink,
#endif
#ifdef SYS_symlinkat
        SYS_symlinkat,
#endif
#ifdef SYS_chmod
        SYS_chmod,
#endif
#ifdef SYS_fchmod
        SYS_fchmod,
#endif
#ifdef SYS_fchmodat
        SYS_fchmodat,
#endif
#ifdef SYS_fchmodat2
        SYS_fchmodat2,
#endif
#ifdef SYS_chown
        SYS_chown,
#endif
#ifdef SYS_lchown
        SYS_lchown,
#endif
#ifdef SYS_fchown
        SYS_fchown,
#endif
#ifdef SYS_fchownat
        SYS_fchownat,
#endif
#ifdef SYS_utimensat
        SYS_utimensat,
#endif
#ifdef SYS_mknod
        SYS_mknod,
#endif
#ifdef SYS_mknodat
        SYS_mknodat,
#endif
#ifdef SYS_getxattr
        SYS_getxattr,
#endif
#ifdef SYS_lgetxattr
        SYS_lgetxattr,
#endif
#ifdef SYS_fgetxattr
        SYS_fgetxattr,
#endif
#ifdef SYS_setxattr
        SYS_setxattr,
#endif
#ifdef SYS_lsetxattr
        SYS_lsetxattr,
#endif
#ifdef SYS_fsetxattr
        SYS_fsetxattr,
#endif
#ifdef SYS_listxattr
        SYS_listxattr,
#endif
#ifdef SYS_llistxattr
        SYS_llistxattr,
#endif
#ifdef SYS_flistxattr
        SYS_flistxattr,
#endif
#ifdef SYS_removexattr
        SYS_removexattr,
#endif
#ifdef SYS_lremovexattr
        SYS_lremovexattr,
#endif
#ifdef SYS_fremovexattr
        SYS_fremovexattr,
#endif
        // Linux 5.13+ Landlock LSM (444..446) and 6.13+ unified *xattrat (463..466)
        444, 445, 446,
        463, 464, 465, 466,
        // Events, pipes, timers, time, random, info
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
#ifdef SYS_signalfd4
        SYS_signalfd4,
#endif
#ifdef SYS_inotify_init1
        SYS_inotify_init1,
#endif
#ifdef SYS_inotify_add_watch
        SYS_inotify_add_watch,
#endif
#ifdef SYS_inotify_rm_watch
        SYS_inotify_rm_watch,
#endif
#ifdef SYS_setitimer
        SYS_setitimer,
#endif
#ifdef SYS_getitimer
        SYS_getitimer,
#endif
#ifdef SYS_alarm
        SYS_alarm,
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
        // Networking & sockets
#ifdef SYS_socket
        SYS_socket,
#endif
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
        // Broker-only / pre-cage syscalls (explicitly EXCLUDED from worker cage below)
#ifdef SYS_seccomp
        SYS_seccomp,
#endif
#ifdef SYS_pidfd_getfd
        SYS_pidfd_getfd,
#endif
#ifdef SYS_pidfd_send_signal
        SYS_pidfd_send_signal,
#endif
    };
    return install_allowlist(allowed, sizeof(allowed) / sizeof(allowed[0]), 0);
}

int linux_syscall_filter_install_worker_cage(void) {
    if (debug_option("no-seccomp")) return 0;
    // Minimal pure-compute + already-open-fd allowlist for a caged worker (refactor/45-sandbox.md,
    // Phase 2). ALL path-taking filesystem syscalls (open/openat/openat2/stat/unlinkat/renameat2/...)
    // and socket(2) are REMOVED and killed immediately with SECCOMP_RET_KILL_PROCESS.
    uint32_t allowed[] = {
        // Process / thread lifecycle, sync, scheduling, signals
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
#ifdef SYS_getpgid
        SYS_getpgid,
#endif
#ifdef SYS_getpgrp
        SYS_getpgrp,
#endif
#ifdef SYS_getsid
        SYS_getsid,
#endif
#ifdef SYS_setpgid
        SYS_setpgid,
#endif
#ifdef SYS_setsid
        SYS_setsid,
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
#ifdef SYS_sched_setaffinity
        SYS_sched_setaffinity,
#endif
#ifdef SYS_sched_getparam
        SYS_sched_getparam,
#endif
#ifdef SYS_sched_setparam
        SYS_sched_setparam,
#endif
#ifdef SYS_sched_getscheduler
        SYS_sched_getscheduler,
#endif
#ifdef SYS_sched_setscheduler
        SYS_sched_setscheduler,
#endif
#ifdef SYS_sched_get_priority_max
        SYS_sched_get_priority_max,
#endif
#ifdef SYS_sched_get_priority_min
        SYS_sched_get_priority_min,
#endif
#ifdef SYS_getpriority
        SYS_getpriority,
#endif
#ifdef SYS_setpriority
        SYS_setpriority,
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
#ifdef SYS_setrlimit
        SYS_setrlimit,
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
        // Memory management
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
#ifdef SYS_mlock
        SYS_mlock,
#endif
#ifdef SYS_munlock
        SYS_munlock,
#endif
#ifdef SYS_mincore
        SYS_mincore,
#endif
        // Already-open fd data plane ONLY (no open/openat/stat/unlink/rename/...)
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
#ifdef SYS_fadvise64
        SYS_fadvise64,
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
        // Pipes, event/epoll/poll/select, timers, clocks, random, info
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
#ifdef SYS_signalfd4
        SYS_signalfd4,
#endif
#ifdef SYS_setitimer
        SYS_setitimer,
#endif
#ifdef SYS_getitimer
        SYS_getitimer,
#endif
#ifdef SYS_alarm
        SYS_alarm,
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
        // Already-open sockets + socketpair ONLY (NO socket(2)!)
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
    return install_allowlist(allowed, sizeof(allowed) / sizeof(allowed[0]), 1);
}

int linux_syscall_filter_harden_landlock_worker(int deny_inet) {
    if (debug_option("no-seccomp")) return 0;
    struct sock_filter filter[64];
    size_t n = 0;
#if !defined(__aarch64__)
    // Preserve shadow-hybrid guest syscall trapping (RIP < MM_ARENA_END -> SIGSYS) before any
    // KILL_PROCESS rule, because KILL_PROCESS takes precedence over TRAP across stacked filters.
    if (debug_option("shadow-hybrid")) {
        filter[n++] =
            (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4);
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(MM_ARENA_END >> 32), 1, 0);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
    }
#endif
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    // 1. Kill broker-only / dangerous syscalls that must NEVER remain available to a worker
#ifdef SYS_pidfd_getfd
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_pidfd_getfd, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif
#ifdef SYS_pidfd_send_signal
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_pidfd_send_signal, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif
#ifdef SYS_tkill
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_tkill, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif
#ifdef SYS_seccomp
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_seccomp, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif
#ifdef SYS_sync
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_sync, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif
#ifdef SYS_fsetxattr
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_fsetxattr, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif
#ifdef SYS_fremovexattr
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_fremovexattr, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif
#ifdef SYS_fchown
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_fchown, 0, 1);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
#endif
    // 2. Restrict kill/tgkill/rt_tgsigqueueinfo to POSIX-Ign signals only (0, SIGCHLD=17, SIGWINCH=28)
#ifdef SYS_kill
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_kill, 0, 5);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]));
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0u, 2, 0);
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17u, 1, 0);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#endif
#ifdef SYS_tgkill
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_tgkill, 0, 4);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]));
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17u, 1, 0);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#endif
#ifdef SYS_rt_tgsigqueueinfo
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_rt_tgsigqueueinfo, 0, 4);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]));
    filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 28u, 1, 0);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EPERM);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
#endif
    // 3. Restrict socket(2): block ALL host AF_UNIX (prevents abstract Unix socket bypass of
    // Landlock v1..v5), AF_NETLINK, AF_PACKET, etc. When deny_inet is set, deny all socket(2).
#ifdef SYS_socket
    if (deny_inet) {
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 0, 1);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EACCES);
    } else {
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_socket, 0, 4);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]));
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 2u /* AF_INET */, 2, 0);
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 10u /* AF_INET6 */, 1, 0);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | EAFNOSUPPORT);
    }
#endif
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

    struct sock_fprog program = {.len = (unsigned short)n, .filter = filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) return -1;
    long result = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program);
    if (result > 0) {
        errno = EAGAIN;
        return -1;
    }
    if (!result) return 0;
    int error = errno;
    if (rosetta_has_no_seccomp(error)) return 0;
    errno = error;
    return -1;
}
