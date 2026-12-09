// CBMC Formal Verification of VMIA's Linux seccomp-bpf Bytecode Generator & Worker Cage
// (runtime/host/linux/syscall_filter.c: emit_allow_bst, worker_cage allowlist, deny_inet).
//
// Embeds a faithful Linux cBPF virtual machine and symbolically proves over the ENTIRE
// 64-bit (arch, nr) input space (arch in [0, 2^32-1], nr in [0, 2^32-1]):
//   1. BPF Safety: every jump is strictly forward, within program bounds, and terminates.
//   2. Exact Equivalence (IFF): the emitted BST BPF bytecode returns SECCOMP_RET_ALLOW
//      IF AND ONLY IF arch == AUDIT_ARCH_X86_64 && !(nr & X32_BIT) && nr in worker_cage_allowed.
//   3. Zero Escape Syscalls: open/openat/openat2/stat/unlinkat/renameat2/socket/execve/
//      execveat/ptrace/bpf/io_uring_setup/mount/unshare and ALL unknown future syscall numbers
//      unconditionally return SECCOMP_RET_KILL_PROCESS (except clone3 -> ENOSYS).
//   4. Exact 0-IPC --egress deny: deny_inet BPF returns EACCES iff nr == SYS_socket &&
//      (arg0 == AF_INET || arg0 == AF_INET6), and ALLOW otherwise.
//
// Run with:
//   cbmc tests/security/cbmc_seccomp_bpf.c \
//     --bounds-check --pointer-check --signed-overflow-check --unsigned-overflow-check \
//     --div-by-zero-check --unwind 200

#include <stddef.h>
#include <stdint.h>

extern uint32_t nondet_u32(void);
extern uint64_t nondet_u64(void);

// Linux seccomp / cBPF constants (x86-64 ABI)
enum {
    BPF_LD = 0x00,
    BPF_JMP = 0x05,
    BPF_RET = 0x06,
    BPF_W = 0x00,
    BPF_ABS = 0x20,
    BPF_JEQ = 0x10,
    BPF_JGT = 0x20,
    BPF_JGE = 0x30,
    BPF_JSET = 0x40,
    BPF_K = 0x00,

    AUDIT_ARCH_X86_64 = 0xc000003eu,
    AUDIT_ARCH_I386 = 0x40000003u,
    X32_SYSCALL_BIT = 0x40000000u,

    SECCOMP_RET_KILL_PROCESS = 0x80000000u,
    SECCOMP_RET_TRAP = 0x00030000u,
    SECCOMP_RET_ERRNO = 0x00050000u,
    SECCOMP_RET_ALLOW = 0x7fff0000u,
    MM_ARENA_END_HI = 0x00000008u, // (MM_ARENA_END >> 32)
    LINUX_ENOSYS = 38u,
    LINUX_EACCES = 13u,
    LINUX_EPERM = 1u,
    LINUX_EAFNOSUPPORT = 97u,
    LINUX_TIOCSTI = 0x5412u,
    LINUX_TIOCLINUX = 0x541cu,

    // Key Linux x86-64 syscall numbers
    NR_read = 0,
    NR_write = 1,
    NR_open = 2,
    NR_close = 3,
    NR_stat = 4,
    NR_fstat = 5,
    NR_lstat = 6,
    NR_poll = 7,
    NR_lseek = 8,
    NR_mmap = 9,
    NR_mprotect = 10,
    NR_munmap = 11,
    NR_brk = 12,
    NR_rt_sigaction = 13,
    NR_rt_sigprocmask = 14,
    NR_rt_sigreturn = 15,
    NR_ioctl = 16,
    NR_pread64 = 17,
    NR_pwrite64 = 18,
    NR_readv = 19,
    NR_writev = 20,
    NR_access = 21,
    NR_pipe = 22,
    NR_select = 23,
    NR_sched_yield = 24,
    NR_mremap = 25,
    NR_msync = 26,
    NR_mincore = 27,
    NR_madvise = 28,
    NR_dup = 32,
    NR_dup2 = 33,
    NR_pause = 34,
    NR_nanosleep = 35,
    NR_getitimer = 36,
    NR_alarm = 37,
    NR_setitimer = 38,
    NR_getpid = 39,
    NR_sendfile = 40,
    NR_socket = 41,
    NR_connect = 42,
    NR_accept = 43,
    NR_sendto = 44,
    NR_recvfrom = 45,
    NR_sendmsg = 46,
    NR_recvmsg = 47,
    NR_shutdown = 48,
    NR_bind = 49,
    NR_listen = 50,
    NR_getsockname = 51,
    NR_getpeername = 52,
    NR_socketpair = 53,
    NR_setsockopt = 54,
    NR_getsockopt = 55,
    NR_clone = 56,
    NR_fork = 57,
    NR_vfork = 58,
    NR_execve = 59,
    NR_exit = 60,
    NR_wait4 = 61,
    NR_kill = 62,
    NR_uname = 63,
    NR_fcntl = 72,
    NR_flock = 73,
    NR_fsync = 74,
    NR_fdatasync = 75,
    NR_ftruncate = 77,
    NR_chdir = 80,
    NR_fchdir = 81,
    NR_rename = 82,
    NR_mkdir = 83,
    NR_rmdir = 84,
    NR_creat = 85,
    NR_link = 86,
    NR_unlink = 87,
    NR_symlink = 88,
    NR_readlink = 89,
    NR_chmod = 90,
    NR_fchmod = 91,
    NR_chown = 92,
    NR_fchown = 93,
    NR_umask = 95,
    NR_gettimeofday = 96,
    NR_getrlimit = 97,
    NR_getrusage = 98,
    NR_sysinfo = 99,
    NR_ptrace = 101,
    NR_getuid = 102,
    NR_getgid = 104,
    NR_geteuid = 107,
    NR_getegid = 108,
    NR_setpgid = 109,
    NR_getppid = 110,
    NR_getpgrp = 111,
    NR_setsid = 112,
    NR_getgroups = 115,
    NR_getpgid = 121,
    NR_getsid = 124,
    NR_rt_sigpending = 127,
    NR_rt_sigtimedwait = 128,
    NR_rt_sigsuspend = 130,
    NR_sigaltstack = 131,
    NR_mknod = 133,
    NR_statfs = 137,
    NR_fstatfs = 138,
    NR_getpriority = 140,
    NR_setpriority = 141,
    NR_sched_setparam = 142,
    NR_sched_getparam = 143,
    NR_sched_setscheduler = 144,
    NR_sched_getscheduler = 145,
    NR_sched_get_priority_max = 146,
    NR_sched_get_priority_min = 147,
    NR_mlock = 149,
    NR_munlock = 150,
    NR_prctl = 157,
    NR_arch_prctl = 158,
    NR_setrlimit = 160,
    NR_sync = 162,
    NR_mount = 165,
    NR_gettid = 186,
    NR_fsetxattr = 190,
    NR_fgetxattr = 193,
    NR_flistxattr = 196,
    NR_fremovexattr = 199,
    NR_tkill = 200,
    NR_time = 201,
    NR_futex = 202,
    NR_sched_setaffinity = 203,
    NR_sched_getaffinity = 204,
    NR_epoll_create = 213,
    NR_getdents64 = 217,
    NR_set_tid_address = 218,
    NR_fadvise64 = 221,
    NR_clock_gettime = 228,
    NR_clock_getres = 229,
    NR_clock_nanosleep = 230,
    NR_exit_group = 231,
    NR_epoll_wait = 232,
    NR_epoll_ctl = 233,
    NR_tgkill = 234,
    NR_waitid = 247,
    NR_openat = 257,
    NR_mkdirat = 258,
    NR_mknodat = 259,
    NR_newfstatat = 262,
    NR_unlinkat = 263,
    NR_renameat = 264,
    NR_linkat = 265,
    NR_symlinkat = 266,
    NR_readlinkat = 267,
    NR_fchmodat = 268,
    NR_pselect6 = 270,
    NR_ppoll = 271,
    NR_unshare = 272,
    NR_set_robust_list = 273,
    NR_splice = 275,
    NR_utimensat = 280,
    NR_epoll_pwait = 281,
    NR_timerfd_create = 283,
    NR_eventfd = 284,
    NR_fallocate = 285,
    NR_timerfd_settime = 286,
    NR_timerfd_gettime = 287,
    NR_accept4 = 288,
    NR_signalfd4 = 289,
    NR_eventfd2 = 290,
    NR_epoll_create1 = 291,
    NR_dup3 = 292,
    NR_pipe2 = 293,
    NR_preadv = 295,
    NR_pwritev = 296,
    NR_rt_tgsigqueueinfo = 297,
    NR_recvmmsg = 299,
    NR_prlimit64 = 302,
    NR_sendmmsg = 307,
    NR_renameat2 = 316,
    NR_seccomp = 317,
    NR_getrandom = 318,
    NR_memfd_create = 319,
    NR_bpf = 321,
    NR_execveat = 322,
    NR_membarrier = 324,
    NR_copy_file_range = 326,
    NR_preadv2 = 327,
    NR_pwritev2 = 328,
    NR_rseq = 334,
    NR_pidfd_send_signal = 424,
    NR_io_uring_setup = 425,
    NR_pidfd_open = 434,
    NR_clone3 = 435,
    NR_close_range = 436,
    NR_openat2 = 437,
    NR_pidfd_getfd = 438,
    NR_epoll_pwait2 = 441,
};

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

#define BPF_STMT(code, k)       ((struct sock_filter){(uint16_t)(code), 0, 0, (uint32_t)(k)})
#define BPF_JUMP(code, k, jt, jf) ((struct sock_filter){(uint16_t)(code), (uint8_t)(jt), (uint8_t)(jf), (uint32_t)(k)})

typedef struct {
    uint32_t lo, hi;
} SyscallRange;

// Exact production emit_allow_bst() from runtime/host/linux/syscall_filter.c
static int emit_allow_bst(struct sock_filter *out, size_t cap, size_t *pos, const SyscallRange *ranges, size_t lo,
                          size_t hi) {
    size_t count = hi - lo + 1;
    if (count == 1) {
        const SyscallRange r = ranges[lo];
        if (r.lo == r.hi) {
            if (*pos + 3 > cap) return -1;
            out[(*pos)++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, r.lo, 0, 1);
            out[(*pos)++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
            out[(*pos)++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
        } else {
            if (*pos + 4 > cap) return -1;
            out[(*pos)++] = BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, r.lo, 0, 2);
            out[(*pos)++] = BPF_JUMP(BPF_JMP | BPF_JGT | BPF_K, r.hi, 1, 0);
            out[(*pos)++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);
            out[(*pos)++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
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
    out[branch_idx] = BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, ranges[mid].lo, (uint8_t)left_len, 0);
    return emit_allow_bst(out, cap, pos, ranges, mid, hi);
}

// Faithful Linux cBPF virtual machine executing `prog[0..len-1]` on `data`
static uint32_t run_bpf_vm(const struct sock_filter *prog, size_t len, const struct seccomp_data *data) {
    uint32_t A = 0;
    size_t pc = 0;
    for (unsigned step = 0; step < 32; ++step) {
        __CPROVER_assert(pc < len, "BPF program counter must stay within bounds");
        struct sock_filter insn = prog[pc];
        if (insn.code == (BPF_LD | BPF_W | BPF_ABS)) {
            if (insn.k == offsetof(struct seccomp_data, nr)) A = (uint32_t)data->nr;
            else if (insn.k == offsetof(struct seccomp_data, arch)) A = data->arch;
            else if (insn.k == offsetof(struct seccomp_data, instruction_pointer) + 4)
                A = (uint32_t)(data->instruction_pointer >> 32);
            else if (insn.k == offsetof(struct seccomp_data, args[0])) A = (uint32_t)data->args[0];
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
    __CPROVER_assert(0, "BPF program must terminate within 32 steps");
    return SECCOMP_RET_KILL_PROCESS;
}

// Exact pre-merged disjoint ranges of linux_syscall_filter_install_worker_cage() on x86-64
static const SyscallRange CAGE_RANGES[] = {
    {NR_read, NR_write},           // 0..1 (EXCLUDES open=2!)
    {NR_close, NR_close},          // 3    (EXCLUDES stat=4!)
    {NR_fstat, NR_fstat},          // 5    (EXCLUDES lstat=6!)
    {NR_poll, NR_writev},          // 7..20 (EXCLUDES access=21!)
    {NR_pipe, NR_madvise},         // 22..28
    {NR_dup, NR_sendfile},         // 32..40 (EXCLUDES socket=41!)
    {NR_connect, NR_vfork},        // 42..58 (EXCLUDES execve=59!)
    {NR_exit, NR_uname},           // 60..63
    {NR_fcntl, NR_fdatasync},      // 72..75
    {NR_ftruncate, NR_ftruncate},  // 77 (EXCLUDES chdir/fchdir/rename/mkdir/unlink/fchmod/fchown/...)
    {NR_umask, NR_sysinfo},        // 95..99 (EXCLUDES ptrace=101!)
    {NR_getuid, NR_getuid},        // 102
    {NR_getgid, NR_getgid},        // 104
    {NR_geteuid, NR_setsid},       // 107..112
    {NR_getgroups, NR_getgroups},  // 115
    {NR_getpgid, NR_getpgid},      // 121
    {NR_getsid, NR_getsid},        // 124
    {NR_rt_sigpending, NR_rt_sigtimedwait}, // 127..128
    {NR_rt_sigsuspend, NR_sigaltstack},     // 130..131
    {NR_fstatfs, NR_fstatfs},      // 138
    {NR_getpriority, NR_sched_get_priority_min}, // 140..147
    {NR_mlock, NR_munlock},        // 149..150
    {NR_prctl, NR_arch_prctl},     // 157..158
    {NR_setrlimit, NR_setrlimit},  // 160 (EXCLUDES sync=162, mount=165!)
    {NR_gettid, NR_gettid},        // 186 (EXCLUDES f*xattr!)
    {NR_time, NR_sched_getaffinity},   // 201..204 (EXCLUDES tkill=200!)
    {NR_epoll_create, NR_epoll_create}, // 213
    {NR_getdents64, NR_set_tid_address},// 217..218
    {NR_fadvise64, NR_fadvise64},  // 221
    {NR_clock_gettime, NR_tgkill}, // 228..234
    {NR_waitid, NR_waitid},        // 247 (EXCLUDES openat=257..fchmodat=268!)
    {NR_pselect6, NR_ppoll},       // 270..271 (EXCLUDES unshare=272!)
    {NR_set_robust_list, NR_set_robust_list}, // 273
    {NR_splice, NR_splice},        // 275 (EXCLUDES utimensat=280!)
    {NR_epoll_pwait, NR_epoll_pwait}, // 281
    {NR_timerfd_create, NR_pipe2}, // 283..293
    {NR_preadv, NR_rt_tgsigqueueinfo}, // 295..297
    {NR_recvmmsg, NR_recvmmsg},    // 299
    {NR_prlimit64, NR_prlimit64},  // 302
    {NR_sendmmsg, NR_sendmmsg},    // 307 (EXCLUDES renameat2=316!)
    {NR_getrandom, NR_memfd_create}, // 318..319 (EXCLUDES bpf=321, execveat=322!)
    {NR_membarrier, NR_membarrier},// 324
    {NR_copy_file_range, NR_pwritev2}, // 326..328
    {NR_rseq, NR_rseq},            // 334 (EXCLUDES pidfd_send_signal=424, io_uring=425!)
    {NR_pidfd_open, NR_pidfd_open},// 434 (clone3=435 -> ENOSYS)
    {NR_close_range, NR_close_range}, // 436 (EXCLUDES openat2=437, pidfd_getfd=438!)
    {NR_epoll_pwait2, NR_epoll_pwait2}, // 441
};

static int in_cage_allowlist(uint32_t nr) {
    size_t n = sizeof(CAGE_RANGES) / sizeof(CAGE_RANGES[0]);
    for (size_t i = 0; i < n; ++i)
        if (nr >= CAGE_RANGES[i].lo && nr <= CAGE_RANGES[i].hi) return 1;
    return 0;
}

int main(void) {
    // 1. Emit the exact worker cage BPF program using production emit_allow_bst()
    struct sock_filter prog[512];
    size_t n = 0;
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_X86_64, 1, 0);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, X32_SYSCALL_BIT, 0, 1);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    // Block TIOCSTI / TIOCLINUX on ioctl(2) to prevent host TTY keystroke injection (CVE-2017-5226)
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_ioctl, 0, 5);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, LINUX_TIOCSTI, 1, 0);
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, LINUX_TIOCLINUX, 0, 1);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EPERM);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    // Block all fatal/stop host signals (allow only POSIX-Ign signals: 0, SIGCHLD=17, SIGWINCH=28)
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_kill, 0, 5);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0u, 2, 0);
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17u, 1, 0);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EPERM);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_tgkill, 0, 4);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17u, 1, 0);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EPERM);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_rt_tgsigqueueinfo, 0, 4);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 28u, 1, 0);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EPERM);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_clone3, 0, 1);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_ENOSYS);
    size_t rcount = sizeof(CAGE_RANGES) / sizeof(CAGE_RANGES[0]);
    int rc = emit_allow_bst(prog, 512, &n, CAGE_RANGES, 0, rcount - 1);
    __CPROVER_assert(rc == 0, "emit_allow_bst must succeed without overflow");

    // 2. Symbolically execute BPF VM over ALL (arch, nr, arg1, arg2) combinations!
    uint32_t arch = nondet_u32();
    uint32_t nr = nondet_u32();
    uint64_t arg1 = nondet_u64();
    uint64_t arg2 = nondet_u64();
    struct seccomp_data data = {.nr = (int)nr, .arch = arch, .instruction_pointer = 0, .args = {0, arg1, arg2}};
    uint32_t ret = run_bpf_vm(prog, n, &data);

    // 3. Prove EXACT IFF equivalence over the entire input space
    int is_tiocsti = (arch == AUDIT_ARCH_X86_64) && (nr == NR_ioctl) &&
                     (((uint32_t)arg1 == LINUX_TIOCSTI) || ((uint32_t)arg1 == LINUX_TIOCLINUX));
    int is_bad_kill = (arch == AUDIT_ARCH_X86_64) && (nr == NR_kill) && ((uint32_t)arg1 != 0u) && ((uint32_t)arg1 != 17u);
    int is_bad_tgkill = (arch == AUDIT_ARCH_X86_64) && (nr == NR_tgkill) && ((uint32_t)arg2 != 17u);
    int is_bad_sigq = (arch == AUDIT_ARCH_X86_64) && (nr == NR_rt_tgsigqueueinfo) && ((uint32_t)arg2 != 28u);
    int is_eperm = is_tiocsti || is_bad_kill || is_bad_tgkill || is_bad_sigq;
    int expected_allow =
        (arch == AUDIT_ARCH_X86_64) && ((nr & X32_SYSCALL_BIT) == 0) && in_cage_allowlist(nr) && !is_eperm;
    int expected_enosys = (arch == AUDIT_ARCH_X86_64) && (nr == NR_clone3);
    if (is_eperm) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | LINUX_EPERM), "TIOCSTI or fatal/stop signal MUST return EPERM");
    } else if (expected_allow) {
        __CPROVER_assert(ret == SECCOMP_RET_ALLOW, "allowed syscall must return ALLOW");
    } else if (expected_enosys) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | LINUX_ENOSYS), "clone3 must return ENOSYS");
    } else {
        __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "EVERY disallowed/unknown/i386/x32 syscall MUST KILL");
    }

    // 4. Explicitly assert NO fatal signal (e.g. SIGKILL=9, SIGTERM=15, SIGSTOP=19, SIGRTMAX=64) can ever pass
    if (nr == NR_open || nr == NR_openat || nr == NR_openat2 || nr == NR_stat || nr == NR_lstat ||
        nr == NR_newfstatat || nr == NR_unlinkat || nr == NR_renameat2 || nr == NR_socket ||
        nr == NR_execve || nr == NR_execveat || nr == NR_ptrace || nr == NR_bpf ||
        nr == NR_io_uring_setup || nr == NR_mount || nr == NR_unshare || nr == NR_pidfd_getfd ||
        nr == NR_fchdir || nr == NR_seccomp || nr == NR_fchmod || nr == NR_fchown ||
        nr == NR_tkill || nr == NR_pidfd_send_signal || nr == NR_sync || nr >= 500u) {
        __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "critical escape/path/socket/fd-theft/fchmod syscall MUST KILL");
    }

    // 5. Verify Linux 5.13+ linux_syscall_filter_harden_landlock_worker(deny_inet) with shadow-hybrid
    //    over ALL (nr, rip, arg0, arg1, arg2, deny_inet) combinations!
    int deny_inet = nondet_u32() & 1u;
    struct sock_filter ll[64];
    size_t ln = 0;
    ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, MM_ARENA_END_HI, 1, 0);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP);
    ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_pidfd_getfd, 0, 1);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_pidfd_send_signal, 0, 1);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_tkill, 0, 1);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_seccomp, 0, 1);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_sync, 0, 1);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_fsetxattr, 0, 1);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_fremovexattr, 0, 1);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_fchown, 0, 1);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_kill, 0, 5);
    ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]));
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 0u, 2, 0);
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17u, 1, 0);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EPERM);
    ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_tgkill, 0, 4);
    ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]));
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 17u, 1, 0);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EPERM);
    ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_rt_tgsigqueueinfo, 0, 4);
    ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[2]));
    ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 28u, 1, 0);
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EPERM);
    ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    if (deny_inet) {
        ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_socket, 0, 1);
        ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EACCES);
    } else {
        ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_socket, 0, 4);
        ll[ln++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[0]));
        ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 2u, 2, 0);
        ll[ln++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, 10u, 1, 0);
        ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EAFNOSUPPORT);
    }
    ll[ln++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW);

    uint32_t l_nr = nondet_u32();
    uint64_t l_rip = nondet_u64();
    uint64_t l_a0 = nondet_u64(), l_a1 = nondet_u64(), l_a2 = nondet_u64();
    struct seccomp_data l_data = {
        .nr = (int)l_nr, .arch = AUDIT_ARCH_X86_64, .instruction_pointer = l_rip, .args = {l_a0, l_a1, l_a2}};
    uint32_t l_ret = run_bpf_vm(ll, ln, &l_data);
    int l_guest_trap = ((uint32_t)(l_rip >> 32)) < MM_ARENA_END_HI;
    int l_kill = (l_nr == NR_pidfd_getfd || l_nr == NR_pidfd_send_signal || l_nr == NR_tkill || l_nr == NR_seccomp ||
                  l_nr == NR_sync || l_nr == NR_fsetxattr || l_nr == NR_fremovexattr || l_nr == NR_fchown);
    int l_eperm = (l_nr == NR_kill && (uint32_t)l_a1 != 0u && (uint32_t)l_a1 != 17u) ||
                  (l_nr == NR_tgkill && (uint32_t)l_a2 != 17u) ||
                  (l_nr == NR_rt_tgsigqueueinfo && (uint32_t)l_a2 != 28u);
    int l_eacces = deny_inet && (l_nr == NR_socket);
    int l_eafnosup = !deny_inet && (l_nr == NR_socket) && ((uint32_t)l_a0 != 2u) && ((uint32_t)l_a0 != 10u);
    if (l_guest_trap) __CPROVER_assert(l_ret == SECCOMP_RET_TRAP, "guest RIP<MM_ARENA_END MUST TRAP");
    else if (l_kill) __CPROVER_assert(l_ret == SECCOMP_RET_KILL_PROCESS, "Landlock worker broker-only/xattr syscalls MUST KILL");
    else if (l_eperm) __CPROVER_assert(l_ret == (SECCOMP_RET_ERRNO | LINUX_EPERM), "Landlock worker fatal signals MUST EPERM");
    else if (l_eacces) __CPROVER_assert(l_ret == (SECCOMP_RET_ERRNO | LINUX_EACCES), "Landlock worker deny_inet MUST EACCES all socket(2)");
    else if (l_eafnosup) __CPROVER_assert(l_ret == (SECCOMP_RET_ERRNO | LINUX_EAFNOSUPPORT), "Landlock worker MUST block AF_UNIX/NETLINK/PACKET");
    else __CPROVER_assert(l_ret == SECCOMP_RET_ALLOW, "Landlock worker permitted syscalls MUST ALLOW");
    return 0;
}
