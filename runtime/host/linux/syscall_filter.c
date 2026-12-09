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

int linux_syscall_filter_install(void) {
    if (debug_option("no-seccomp")) return 0;
    // Host-domain syscalls the broker and workers never legitimately invoke: killing them in
    // seccomp-bpf (Linux 3.5+, non-privileged) blocks host binary execution, cross-process
    // memory/ptrace attacks on the broker or siblings, and high-risk kernel attack surfaces
    // even if a worker is compromised. Placed AFTER the shadow-hybrid RIP < MM_ARENA_END trap
    // so guest-domain execve/ptrace/etc. still trap via SIGSYS to vmia's kernel.
    static const uint32_t denied_host_syscalls[] = {
#ifdef SYS_execve
        SYS_execve,
#endif
#ifdef SYS_execveat
        SYS_execveat,
#endif
#ifdef SYS_ptrace
        SYS_ptrace,
#endif
#ifdef SYS_process_vm_readv
        SYS_process_vm_readv,
#endif
#ifdef SYS_process_vm_writev
        SYS_process_vm_writev,
#endif
#ifdef SYS_kcmp
        SYS_kcmp,
#endif
#ifdef SYS_bpf
        SYS_bpf,
#endif
#ifdef SYS_io_uring_setup
        SYS_io_uring_setup,
#endif
#ifdef SYS_io_uring_enter
        SYS_io_uring_enter,
#endif
#ifdef SYS_io_uring_register
        SYS_io_uring_register,
#endif
#ifdef SYS_userfaultfd
        SYS_userfaultfd,
#endif
#ifdef SYS_perf_event_open
        SYS_perf_event_open,
#endif
#ifdef SYS_unshare
        SYS_unshare,
#endif
#ifdef SYS_setns
        SYS_setns,
#endif
#ifdef SYS_mount
        SYS_mount,
#endif
#ifdef SYS_umount2
        SYS_umount2,
#endif
#ifdef SYS_pivot_root
        SYS_pivot_root,
#endif
#ifdef SYS_chroot
        SYS_chroot,
#endif
#ifdef SYS_kexec_load
        SYS_kexec_load,
#endif
#ifdef SYS_kexec_file_load
        SYS_kexec_file_load,
#endif
#ifdef SYS_init_module
        SYS_init_module,
#endif
#ifdef SYS_finit_module
        SYS_finit_module,
#endif
#ifdef SYS_delete_module
        SYS_delete_module,
#endif
#ifdef SYS_keyctl
        SYS_keyctl,
#endif
#ifdef SYS_add_key
        SYS_add_key,
#endif
#ifdef SYS_request_key
        SYS_request_key,
#endif
#ifdef SYS_reboot
        SYS_reboot,
#endif
#ifdef SYS_swapon
        SYS_swapon,
#endif
#ifdef SYS_swapoff
        SYS_swapoff,
#endif
#ifdef SYS_acct
        SYS_acct,
#endif
#ifdef SYS_quotactl
        SYS_quotactl,
#endif
#ifdef SYS_sethostname
        SYS_sethostname,
#endif
#ifdef SYS_setdomainname
        SYS_setdomainname,
#endif
#ifdef SYS_settimeofday
        SYS_settimeofday,
#endif
#ifdef SYS_clock_settime
        SYS_clock_settime,
#endif
#ifdef SYS_adjtimex
        SYS_adjtimex,
#endif
#ifdef SYS_modify_ldt
        SYS_modify_ldt,
#endif
#ifdef SYS_ioperm
        SYS_ioperm,
#endif
#ifdef SYS_iopl
        SYS_iopl,
#endif
    };
    enum { MAX_FILTER = 96 };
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
    // (guest native pages) as SIGSYS before applying the host-domain denylist.
    if (debug_option("shadow-hybrid")) {
        filter[n++] =
            (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4);
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(MM_ARENA_END >> 32), 1, 0);
        filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
    }
#endif
    // 3. Host-domain denylist: load nr once and jump to the shared KILL instruction on match.
    const size_t denied_count = sizeof(denied_host_syscalls) / sizeof(denied_host_syscalls[0]);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    for (size_t i = 0; i < denied_count; ++i) {
        // Jump over remaining comparisons + the ALLOW instruction to reach KILL.
        unsigned char jt = (unsigned char)(denied_count - i);
        filter[n++] = (struct sock_filter)BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, denied_host_syscalls[i], jt, 0);
    }
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
    filter[n++] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);

    struct sock_fprog program = {.len = (unsigned short)n, .filter = filter};
    // Without CAP_SYS_ADMIN a filter needs no_new_privs, which changes nothing for the worker: it
    // never executes a host program (a guest execve replaces the guest program in this worker).
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) return -1;
    long result = syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program);
    if (result > 0) { // the id of a thread that could not take the filter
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
