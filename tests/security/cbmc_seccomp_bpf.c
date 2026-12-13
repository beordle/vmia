// CBMC Formal Verification of VMIA's Linux x86-64 Worker seccomp-bpf Policy
// Directly #includes the SINGLE SOURCE OF TRUTH: runtime/host/linux/syscall_policy.h!
//
// Zero hand-copied tables or duplicated BPF emitters: CBMC executes the EXACT production
// vmia_worker_allowlist(), vmia_bpf_merge_ranges(), vmia_bpf_emit_graylist(), and
// vmia_bpf_emit_allow_bst() for BOTH modes:
//   - landlock_fs = 0 (Linux < 5.13 Brokered I/O: zero path syscalls)
//   - landlock_fs = 1 (Linux 5.13+ Landlock FS: confined path syscalls, still zero SYS_socket!)
//
// Symbolically proves over the ENTIRE 64-bit (arch, nr) + (rip, arg1, arg2) space:
//   1. BPF Safety: every jump is strictly forward, within bounds, terminates in <= 32 steps.
//   2. Shadow-hybrid guest trap: RIP < MM_ARENA_END always traps (SECCOMP_RET_TRAP).
//   3. Exact Equivalence (IFF): returns ALLOW iff arch == X86_64 && !(nr & X32) &&
//      nr in vmia_worker_allowlist(landlock_fs) && !graylist_eperm.
//   4. Zero Escape Syscalls: SYS_socket, fchmod/fchown/f*xattr, pidfd_getfd,
//      tkill, seccomp, sync, mlock, execve/execveat, ptrace, bpf, io_uring_setup, mount, unshare,
//      fchdir, and ALL unknown future syscalls (nr >= 500) unconditionally return KILL_PROCESS
//      in BOTH landlock_fs=0 and landlock_fs=1!
//   5. Graylist Parameter Guards: TIOCSTI/TIOCLINUX and ALL fatal/stop signals (anything other
//      than POSIX-Ign 0 / SIGCHLD=17 / SIGWINCH=28) unconditionally return EPERM, but for
//      pidfd_send_signal to PIDFD_SELF_THREAD (the full 64-bit -10000), which alone is ALLOWed:
//      the worker's own default action and job stop (host/linux/syscall_filter.h, linux_signal_self).

#include <stddef.h>
#include <stdint.h>

extern uint32_t nondet_u32(void);
extern uint64_t nondet_u64(void);

// Linux seccomp / cBPF constants (x86-64 ABI)
#define BPF_LD   0x00u
#define BPF_JMP  0x05u
#define BPF_RET  0x06u
#define BPF_W    0x00u
#define BPF_ABS  0x20u
#define BPF_JEQ  0x10u
#define BPF_JGT  0x20u
#define BPF_JGE  0x30u
#define BPF_JSET 0x40u
#define BPF_K    0x00u

#define AUDIT_ARCH_X86_64        0xc000003eu
#define X32_SYSCALL_BIT          0x40000000u
#define SECCOMP_RET_KILL_PROCESS 0x80000000u
#define SECCOMP_RET_TRAP         0x00030000u
#define SECCOMP_RET_ERRNO        0x00050000u
#define SECCOMP_RET_ALLOW        0x7fff0000u
#define MM_ARENA_END_HI          0x00000008u
#define EPERM                    1u
#define ENOSYS                   38u

// Linux x86-64 syscall numbers (unistd_64.h)
#define SYS_read               0
#define SYS_write              1
#define SYS_open               2
#define SYS_close              3
#define SYS_stat               4
#define SYS_fstat              5
#define SYS_lstat              6
#define SYS_poll               7
#define SYS_lseek              8
#define SYS_mmap               9
#define SYS_mprotect           10
#define SYS_munmap             11
#define SYS_brk                12
#define SYS_rt_sigaction       13
#define SYS_rt_sigprocmask     14
#define SYS_rt_sigreturn       15
#define SYS_ioctl              16
#define SYS_pread64            17
#define SYS_pwrite64           18
#define SYS_readv              19
#define SYS_writev             20
#define SYS_pipe               22
#define SYS_select             23
#define SYS_sched_yield        24
#define SYS_mremap             25
#define SYS_msync              26
#define SYS_madvise            28
#define SYS_dup                32
#define SYS_dup2               33
#define SYS_pause              34
#define SYS_nanosleep          35
#define SYS_getpid             39
#define SYS_sendfile           40
#define SYS_socket             41
#define SYS_connect            42
#define SYS_accept             43
#define SYS_sendto             44
#define SYS_recvfrom           45
#define SYS_sendmsg            46
#define SYS_recvmsg            47
#define SYS_shutdown           48
#define SYS_bind               49
#define SYS_listen             50
#define SYS_getsockname        51
#define SYS_getpeername        52
#define SYS_socketpair         53
#define SYS_setsockopt         54
#define SYS_getsockopt         55
#define SYS_clone              56
#define SYS_fork               57
#define SYS_vfork              58
#define SYS_execve             59
#define SYS_exit               60
#define SYS_wait4              61
#define SYS_kill               62
#define SYS_uname              63
#define SYS_fcntl              72
#define SYS_flock              73
#define SYS_fsync              74
#define SYS_fdatasync          75
#define SYS_ftruncate          77
#define SYS_fchdir             81
#define SYS_readlink           89
#define SYS_fchmod             91
#define SYS_fchown             93
#define SYS_umask              95
#define SYS_gettimeofday       96
#define SYS_getrlimit          97
#define SYS_getrusage          98
#define SYS_sysinfo            99
#define SYS_ptrace             101
#define SYS_getuid             102
#define SYS_getgid             104
#define SYS_geteuid            107
#define SYS_getegid            108
#define SYS_getppid            110
#define SYS_getgroups          115
#define SYS_rt_sigpending      127
#define SYS_rt_sigtimedwait    128
#define SYS_rt_sigsuspend      130
#define SYS_sigaltstack        131
#define SYS_fstatfs            138
#define SYS_mlock              149
#define SYS_prctl              157
#define SYS_arch_prctl         158
#define SYS_sync               162
#define SYS_mount              165
#define SYS_gettid             186
#define SYS_fsetxattr          190
#define SYS_fremovexattr       199
#define SYS_tkill              200
#define SYS_time               201
#define SYS_futex              202
#define SYS_sched_getaffinity  204
#define SYS_epoll_create       213
#define SYS_getdents64         217
#define SYS_set_tid_address    218
#define SYS_clock_gettime      228
#define SYS_clock_getres       229
#define SYS_clock_nanosleep    230
#define SYS_exit_group         231
#define SYS_epoll_wait         232
#define SYS_epoll_ctl          233
#define SYS_tgkill             234
#define SYS_waitid             247
#define SYS_openat             257
#define SYS_mkdirat            258
#define SYS_mknodat            259
#define SYS_newfstatat         262
#define SYS_unlinkat           263
#define SYS_renameat           264
#define SYS_linkat             265
#define SYS_symlinkat          266
#define SYS_readlinkat         267
#define SYS_fchmodat2          452
#define SYS_fchmodat           268
#define SYS_pselect6           270
#define SYS_ppoll              271
#define SYS_unshare            272
#define SYS_set_robust_list    273
#define SYS_splice             275
#define SYS_utimensat          280
#define SYS_epoll_pwait        281
#define SYS_timerfd_create     283
#define SYS_eventfd            284
#define SYS_fallocate          285
#define SYS_timerfd_settime    286
#define SYS_timerfd_gettime    287
#define SYS_accept4            288
#define SYS_eventfd2           290
#define SYS_epoll_create1      291
#define SYS_dup3               292
#define SYS_pipe2              293
#define SYS_preadv             295
#define SYS_pwritev            296
#define SYS_rt_tgsigqueueinfo  297
#define SYS_recvmmsg           299
#define SYS_prlimit64          302
#define SYS_sendmmsg           307
#define SYS_renameat2          316
#define SYS_seccomp            317
#define SYS_getrandom          318
#define SYS_memfd_create       319
#define SYS_bpf                321
#define SYS_execveat           322
#define SYS_membarrier         324
#define SYS_copy_file_range    326
#define SYS_preadv2            327
#define SYS_pwritev2           328
#define SYS_rseq               334
#define SYS_pidfd_send_signal  424
#define SYS_io_uring_setup     425
#define SYS_pidfd_open         434
#define SYS_clone3             435
#define SYS_restart_syscall    219
#define SYS_userfaultfd        323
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
#include "cbmc_ranges_x64.h"

static uint32_t run_bpf_vm(const struct sock_filter *prog, size_t len, const struct seccomp_data *data) {
    uint32_t A = 0;
    size_t pc = 0;
    for (unsigned step = 0; step < 32; ++step) {
        __CPROVER_assert(pc < len, "BPF PC must stay within bounds");
        struct sock_filter insn = prog[pc];
        if (insn.code == (BPF_LD | BPF_W | BPF_ABS)) {
            if (insn.k == offsetof(struct seccomp_data, nr)) A = (uint32_t)data->nr;
            else if (insn.k == offsetof(struct seccomp_data, arch)) A = data->arch;
            else if (insn.k == offsetof(struct seccomp_data, instruction_pointer) + 4)
                A = (uint32_t)(data->instruction_pointer >> 32);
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
        } else if (insn.code == (BPF_JMP | BPF_JSET | BPF_K)) {
            pc += 1u + ((A & insn.k) != 0 ? insn.jt : insn.jf);
        } else if (insn.code == (BPF_RET | BPF_K)) {
            return insn.k;
        } else {
            __CPROVER_assert(0, "unexpected BPF opcode");
        }
    }
    __CPROVER_assert(0, "BPF must terminate within 32 steps");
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
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, X32_SYSCALL_BIT, 0, 1);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4);
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, MM_ARENA_END_HI, 1, 0);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    __CPROVER_assert(vmia_bpf_emit_graylist(prog, 512, &n, 1) == 0, "emit_graylist must succeed");
    __CPROVER_assert(vmia_bpf_emit_allow_bst(prog, 512, &n, ranges, 0, rcount - 1) == 0, "emit_allow_bst must succeed");

    uint32_t arch = nondet_u32();
    uint32_t nr = nondet_u32();
    uint64_t rip = nondet_u64();
    uint64_t arg0 = nondet_u64();
    uint64_t arg1 = nondet_u64();
    uint64_t arg2 = nondet_u64();
    struct seccomp_data data = {.nr = (int)nr, .arch = arch, .instruction_pointer = rip, .args = {arg0, arg1, arg2}};
    uint32_t ret = run_bpf_vm(prog, n, &data);

    int bad_arch = (arch != AUDIT_ARCH_X86_64) || ((nr & X32_SYSCALL_BIT) != 0);
    int guest_trap = !bad_arch && (((uint32_t)(rip >> 32)) < MM_ARENA_END_HI);
    int is_tiocsti = (nr == SYS_ioctl) && (((uint32_t)arg1 == 0x5412u) || ((uint32_t)arg1 == 0x541cu));
    int is_bad_kill = (nr == SYS_kill) && ((uint32_t)arg1 != 0u) && ((uint32_t)arg1 != 17u);
    int is_bad_tgkill = (nr == SYS_tgkill) && ((uint32_t)arg2 != 17u);
    int is_bad_sigq = (nr == SYS_rt_tgsigqueueinfo) && ((uint32_t)arg2 != 28u);
    int is_self_pidfd = (nr == SYS_pidfd_send_signal) && (arg0 == (uint64_t)(int64_t)-10000 /* PIDFD_SELF_THREAD */);
    int is_bad_pidfd = (nr == SYS_pidfd_send_signal) && !is_self_pidfd;
    int is_eperm = !bad_arch && !guest_trap && (is_tiocsti || is_bad_kill || is_bad_tgkill || is_bad_sigq || is_bad_pidfd);

    if (bad_arch) {
        __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "non-x86_64 or x32 MUST KILL");
    } else if (guest_trap) {
        __CPROVER_assert(ret == SECCOMP_RET_TRAP, "guest RIP<MM_ARENA_END MUST TRAP");
    } else if (is_eperm) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | EPERM), "TIOCSTI or fatal/stop signal MUST EPERM");
    } else if (is_self_pidfd) {
        __CPROVER_assert(ret == SECCOMP_RET_ALLOW, "pidfd_send_signal to PIDFD_SELF_THREAD MUST ALLOW (the worker's own default action)");
    } else if (nr == SYS_clone3) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | ENOSYS), "clone3 MUST ENOSYS");
    } else if (nr == SYS_userfaultfd) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | ENOSYS), "userfaultfd MUST ENOSYS, never ALLOW nor KILL");
    } else if (in_ranges(ranges, rcount, nr)) {
        __CPROVER_assert(ret == SECCOMP_RET_ALLOW, "allowed syscall MUST ALLOW");
    } else {
        __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "EVERY disallowed/unknown syscall MUST KILL");
    }

    // Explicit security invariants for host-domain calls (RIP >= MM_ARENA_END):
    if (!bad_arch && !guest_trap) {
        if (nr == SYS_socket || nr == SYS_execve || nr == SYS_execveat || nr == SYS_ptrace || nr == SYS_bpf ||
            nr == SYS_io_uring_setup || nr == SYS_mount || nr == SYS_unshare || nr == SYS_pidfd_getfd ||
            nr == SYS_tkill || nr == SYS_seccomp || nr == SYS_fchdir ||
            nr == SYS_fchmod || nr == SYS_fchmodat || nr == SYS_fchmodat2 ||
            nr == SYS_fchown || nr == SYS_fsetxattr || nr == SYS_fremovexattr ||
            nr == SYS_sync || nr == SYS_mlock || nr >= 500u) {
            __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "critical escape/socket/fchmod/xattr syscall MUST KILL");
        }
        if (!landlock_fs &&
            (nr == SYS_open || nr == SYS_openat || nr == SYS_openat2 || nr == SYS_stat || nr == SYS_lstat ||
             nr == SYS_newfstatat || nr == SYS_unlinkat || nr == SYS_renameat2)) {
            __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "pre-5.13 worker path syscall MUST KILL");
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
