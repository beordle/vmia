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
    struct sock_filter filter[] = {
#if defined(__aarch64__)
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
#else
        // int 0x80 and sysenter enter the kernel with AUDIT_ARCH_I386.
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        // The x32 ABI's numbers have AUDIT_ARCH_X86_64 too.
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, __X32_SYSCALL_BIT, 0, 1),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS),
        // Optional (--debug shadow-hybrid): trap any syscall executed below MM_ARENA_END
        // (guest native pages) as SIGSYS; allow vmia worker & shadow banks above MM_ARENA_END.
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
        BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, (uint32_t)(MM_ARENA_END >> 32), 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
#endif
    };
    size_t count = sizeof(filter) / sizeof(filter[0]);
#if !defined(__aarch64__)
    if (!debug_option("shadow-hybrid")) {
        // Without shadow-hybrid, keep the original allow-all-x86_64-syscalls tail.
        filter[count - 4] = (struct sock_filter)BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
        count -= 3;
    }
#endif
    struct sock_fprog program = {.len = (unsigned short)count, .filter = filter};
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
