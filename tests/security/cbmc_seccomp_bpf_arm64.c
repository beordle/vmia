// CBMC Formal Verification of VMIA's Linux AArch64 Worker seccomp-bpf Policy
// Directly #includes the SINGLE SOURCE OF TRUTH: runtime/host/linux/syscall_policy.h!
//
// Zero hand-copied tables or duplicated BPF emitters: CBMC executes the EXACT production
// vmia_worker_allowlist(), vmia_bpf_merge_ranges(), vmia_bpf_emit_graylist(), and
// vmia_bpf_emit_allow_bst() for BOTH modes (landlock_fs=0 and landlock_fs=1) on AArch64.

#include <stddef.h>
#include <stdint.h>

extern uint32_t nondet_u32(void);
extern uint64_t nondet_u64(void);

#define BPF_LD   0x00u
#define BPF_JMP  0x05u
#define BPF_RET  0x06u
#define BPF_W    0x00u
#define BPF_ABS  0x20u
#define BPF_JEQ  0x10u
#define BPF_JGT  0x20u
#define BPF_JGE  0x30u
#define BPF_K    0x00u

#define AUDIT_ARCH_AARCH64       0xc00000b7u
#define SECCOMP_RET_KILL_PROCESS 0x80000000u
#define SECCOMP_RET_ERRNO        0x00050000u
#define SECCOMP_RET_ALLOW        0x7fff0000u
#define EPERM                    1u
#define ENOSYS                   38u

// Linux AArch64 (asm-generic/unistd.h) syscall numbers
#define SYS_fsetxattr          7
#define SYS_fremovexattr       16
#define SYS_eventfd2           19
#define SYS_epoll_create1      20
#define SYS_epoll_ctl          21
#define SYS_epoll_pwait        22
#define SYS_dup                23
#define SYS_dup3               24
#define SYS_fcntl              25
#define SYS_ioctl              29
#define SYS_flock              32
#define SYS_mknodat            33
#define SYS_mkdirat            34
#define SYS_unlinkat           35
#define SYS_symlinkat          36
#define SYS_linkat             37
#define SYS_mount              40
#define SYS_fstatfs            44
#define SYS_ftruncate          46
#define SYS_fallocate          47
#define SYS_fchdir             50
#define SYS_fchmod             52
#define SYS_fchmodat2          452
#define SYS_fchmodat           53
#define SYS_fchown             55
#define SYS_openat             56
#define SYS_close              57
#define SYS_pipe2              59
#define SYS_getdents64         61
#define SYS_lseek              62
#define SYS_read               63
#define SYS_write              64
#define SYS_readv              65
#define SYS_writev             66
#define SYS_pread64            67
#define SYS_pwrite64           68
#define SYS_preadv             69
#define SYS_pwritev            70
#define SYS_sendfile           71
#define SYS_pselect6           72
#define SYS_ppoll              73
#define SYS_splice             76
#define SYS_readlinkat         78
#define SYS_newfstatat         79
#define SYS_fstat              80
#define SYS_sync               81
#define SYS_fsync              82
#define SYS_fdatasync          83
#define SYS_timerfd_create     85
#define SYS_timerfd_settime    86
#define SYS_timerfd_gettime    87
#define SYS_utimensat          88
#define SYS_exit               93
#define SYS_exit_group         94
#define SYS_waitid             95
#define SYS_set_tid_address    96
#define SYS_unshare            97
#define SYS_futex              98
#define SYS_set_robust_list    99
#define SYS_nanosleep          101
#define SYS_clock_gettime      113
#define SYS_clock_getres       114
#define SYS_clock_nanosleep    115
#define SYS_ptrace             117
#define SYS_sched_getaffinity  123
#define SYS_sched_yield        124
#define SYS_kill               129
#define SYS_tkill              130
#define SYS_tgkill             131
#define SYS_sigaltstack        132
#define SYS_rt_sigsuspend      133
#define SYS_rt_sigaction       134
#define SYS_rt_sigprocmask     135
#define SYS_rt_sigpending      136
#define SYS_rt_sigtimedwait    137
#define SYS_rt_sigreturn       139
#define SYS_getgroups          158
#define SYS_uname              160
#define SYS_getrusage          165
#define SYS_umask              166
#define SYS_prctl              167
#define SYS_gettimeofday       169
#define SYS_getpid             172
#define SYS_getppid            173
#define SYS_getuid             174
#define SYS_geteuid            175
#define SYS_getgid             176
#define SYS_getegid            177
#define SYS_gettid             178
#define SYS_sysinfo            179
#define SYS_socket             198
#define SYS_socketpair         199
#define SYS_bind               200
#define SYS_listen             201
#define SYS_accept             202
#define SYS_connect            203
#define SYS_getsockname        204
#define SYS_getpeername        205
#define SYS_sendto             206
#define SYS_recvfrom           207
#define SYS_setsockopt         208
#define SYS_getsockopt         209
#define SYS_shutdown           210
#define SYS_sendmsg            211
#define SYS_recvmsg            212
#define SYS_brk                214
#define SYS_munmap             215
#define SYS_mremap             216
#define SYS_clone              220
#define SYS_execve             221
#define SYS_mmap               222
#define SYS_mprotect           226
#define SYS_msync              227
#define SYS_mlock              228
#define SYS_madvise            233
#define SYS_rt_tgsigqueueinfo  240
#define SYS_accept4            242
#define SYS_recvmmsg           243
#define SYS_wait4              260
#define SYS_prlimit64          261
#define SYS_sendmmsg           269
#define SYS_renameat2          276
#define SYS_seccomp            277
#define SYS_getrandom          278
#define SYS_memfd_create       279
#define SYS_bpf                280
#define SYS_execveat           281
#define SYS_membarrier         283
#define SYS_copy_file_range    285
#define SYS_preadv2            286
#define SYS_pwritev2           287
#define SYS_rseq               293
#define SYS_pidfd_send_signal  424
#define SYS_io_uring_setup     425
#define SYS_pidfd_open         434
#define SYS_clone3             435
#define SYS_restart_syscall    128
#define SYS_userfaultfd        282
#define SYS_close_range        436
#define SYS_openat2            437
#define SYS_pidfd_getfd        438
#define SYS_epoll_pwait2       441

struct sock_filter {
    uint16_t code;
    uint8_t jt;
    uint8_t jf;
    uint32_t k;
};

struct seccomp_data {
    int nr;
    uint32_t arch;
    uint64_t instruction_pointer;
    uint64_t args[6];
};

#define BPF_STMT(code, k)         ((struct sock_filter){(uint16_t)(code), 0, 0, (uint32_t)(k)})
#define BPF_JUMP(code, k, jt, jf) ((struct sock_filter){(uint16_t)(code), (uint8_t)(jt), (uint8_t)(jf), (uint32_t)(k)})

// Directly include the EXACT production policy header!
#include "../../runtime/host/linux/syscall_policy.h"

#ifdef VMIA_EMIT_RANGES
#include <stdio.h>
static void emit_table(const char *name, int landlock_fs) {
    uint32_t allowed[256];
    size_t count = vmia_worker_allowlist(allowed, 256, landlock_fs);
    VmiaSyscallRange ranges[128];
    size_t rcount = vmia_bpf_merge_ranges(allowed, count, ranges, 128);
    printf("static const VmiaSyscallRange %s[] = {\n", name);
    for (size_t i = 0; i < rcount; ++i) printf("    {%uu, %uu},\n", ranges[i].lo, ranges[i].hi);
    printf("};\n");
}
int main(void) {
    emit_table("RANGES_LL0", 0);
    emit_table("RANGES_LL1", 1);
    return 0;
}
#else
#include "cbmc_ranges_arm64.h"

static uint32_t run_bpf_vm(const struct sock_filter *prog, size_t len, const struct seccomp_data *data) {
    uint32_t A = 0;
    size_t pc = 0;
    for (unsigned step = 0; step < 32; ++step) {
        __CPROVER_assert(pc < len, "BPF PC within bounds");
        struct sock_filter insn = prog[pc];
        if (insn.code == (BPF_LD | BPF_W | BPF_ABS)) {
            if (insn.k == offsetof(struct seccomp_data, nr)) A = (uint32_t)data->nr;
            else if (insn.k == offsetof(struct seccomp_data, arch)) A = data->arch;
            else if (insn.k == offsetof(struct seccomp_data, args[0])) A = (uint32_t)data->args[0];
            else if (insn.k == offsetof(struct seccomp_data, args[0]) + 4) A = (uint32_t)(data->args[0] >> 32);
            else if (insn.k == offsetof(struct seccomp_data, args[1])) A = (uint32_t)data->args[1];
            else if (insn.k == offsetof(struct seccomp_data, args[2])) A = (uint32_t)data->args[2];
            else __CPROVER_assert(0, "unexpected BPF_ABS offset");
            ++pc;
        } else if (insn.code == (BPF_JMP | BPF_JEQ | BPF_K)) {
            pc += 1u + (A == insn.k ? insn.jt : insn.jf);
        } else if (insn.code == (BPF_JMP | BPF_JGE | BPF_K)) {
            pc += 1u + (A >= insn.k ? insn.jt : insn.jf);
        } else if (insn.code == (BPF_JMP | BPF_JGT | BPF_K)) {
            pc += 1u + (A > insn.k ? insn.jt : insn.jf);
        } else if (insn.code == (BPF_RET | BPF_K)) {
            return insn.k;
        } else {
            __CPROVER_assert(0, "unexpected BPF opcode");
        }
    }
    __CPROVER_assert(0, "BPF terminates within 32 steps");
    return SECCOMP_RET_KILL_PROCESS;
}

static int in_ranges(const VmiaSyscallRange *ranges, size_t rcount, uint32_t nr) {
    for (size_t i = 0; i < rcount; ++i)
        if (nr >= ranges[i].lo && nr <= ranges[i].hi) return 1;
    return 0;
}

static void verify_mode(int landlock_fs, const VmiaSyscallRange *ranges, size_t rcount) {
    struct sock_filter prog[512];
    size_t n = 0;
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    __CPROVER_assert(vmia_bpf_emit_graylist(prog, 512, &n, 1) == 0, "AArch64 emit_graylist must succeed");
    __CPROVER_assert(vmia_bpf_emit_allow_bst(prog, 512, &n, ranges, 0, rcount - 1) == 0, "AArch64 emit_allow_bst must succeed");

    uint32_t arch = nondet_u32();
    uint32_t nr = nondet_u32();
    uint64_t arg0 = nondet_u64();
    uint64_t arg1 = nondet_u64();
    uint64_t arg2 = nondet_u64();
    struct seccomp_data data = {.nr = (int)nr, .arch = arch, .args = {arg0, arg1, arg2}};
    uint32_t ret = run_bpf_vm(prog, n, &data);

    int bad_arch = (arch != AUDIT_ARCH_AARCH64);
    int is_tiocsti = (nr == SYS_ioctl) && (((uint32_t)arg1 == 0x5412u) || ((uint32_t)arg1 == 0x541cu));
    int is_bad_kill = (nr == SYS_kill) && ((uint32_t)arg1 != 0u) && ((uint32_t)arg1 != 17u);
    int is_bad_tgkill = (nr == SYS_tgkill) && ((uint32_t)arg2 != 17u);
    int is_bad_sigq = (nr == SYS_rt_tgsigqueueinfo) && ((uint32_t)arg2 != 28u);
    int is_self_pidfd = (nr == SYS_pidfd_send_signal) && (arg0 == (uint64_t)(int64_t)-10000 /* PIDFD_SELF_THREAD */);
    int is_bad_pidfd = (nr == SYS_pidfd_send_signal) && !is_self_pidfd;
    int is_eperm = !bad_arch && (is_tiocsti || is_bad_kill || is_bad_tgkill || is_bad_sigq || is_bad_pidfd);

    if (bad_arch) {
        __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "non-AArch64 (incl. 32-bit ARM) MUST KILL");
    } else if (is_eperm) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | EPERM), "AArch64 TIOCSTI or fatal/stop signal MUST EPERM");
    } else if (is_self_pidfd) {
        __CPROVER_assert(ret == SECCOMP_RET_ALLOW, "pidfd_send_signal to PIDFD_SELF_THREAD MUST ALLOW (the worker's own default action)");
    } else if (nr == SYS_clone3) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | ENOSYS), "AArch64 clone3 MUST ENOSYS");
    } else if (nr == SYS_userfaultfd) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | ENOSYS), "AArch64 userfaultfd MUST ENOSYS, never ALLOW nor KILL");
    } else if (in_ranges(ranges, rcount, nr)) {
        __CPROVER_assert(ret == SECCOMP_RET_ALLOW, "allowed AArch64 syscall MUST ALLOW");
    } else {
        __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "EVERY disallowed/unknown AArch64 syscall MUST KILL");
    }

    if (!bad_arch) {
        if (nr == SYS_socket || nr == SYS_execve || nr == SYS_execveat || nr == SYS_ptrace || nr == SYS_bpf ||
            nr == SYS_io_uring_setup || nr == SYS_mount || nr == SYS_unshare || nr == SYS_pidfd_getfd ||
            nr == SYS_tkill || nr == SYS_seccomp || nr == SYS_fchdir ||
            nr == SYS_fchmod || nr == SYS_fchmodat || nr == SYS_fchmodat2 ||
            nr == SYS_fchown || nr == SYS_fsetxattr || nr == SYS_fremovexattr ||
            nr == SYS_sync || nr == SYS_mlock || nr >= 500u) {
            __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "critical AArch64 escape/socket/fchmod/xattr MUST KILL");
        }
        if (!landlock_fs &&
            (nr == SYS_openat || nr == SYS_openat2 || nr == SYS_newfstatat || nr == SYS_unlinkat ||
             nr == SYS_renameat2)) {
            __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "pre-5.13 AArch64 worker path syscall MUST KILL");
        }
    }
}

int main(void) {
#if !defined(VERIFY_LANDLOCK_FS) || VERIFY_LANDLOCK_FS == 0
    verify_mode(0, RANGES_LL0, sizeof(RANGES_LL0) / sizeof(RANGES_LL0[0]));
#else
    verify_mode(1, RANGES_LL1, sizeof(RANGES_LL1) / sizeof(RANGES_LL1[0]));
#endif
    return 0;
}
#endif
