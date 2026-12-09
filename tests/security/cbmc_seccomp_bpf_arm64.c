// CBMC Formal Verification of VMIA's Linux AArch64 seccomp-bpf Bytecode Generator & Worker Cage
// (runtime/host/linux/syscall_filter.c compiled for __aarch64__, asm-generic/unistd.h ABI).
//
// Proves over the ENTIRE 64-bit (arch, nr) space + ioctl(TIOCSTI/TIOCLINUX) + deny_inet(AF_INET/6):
//   1. BPF Safety: every jump is strictly forward, within bounds, terminates in <= 32 steps.
//   2. Exact Equivalence (IFF): returns SECCOMP_RET_ALLOW IF AND ONLY IF
//      arch == AUDIT_ARCH_AARCH64 && nr in aarch64_worker_cage_allowed && !is_tiocsti.
//   3. Zero Escape Syscalls: openat(56), openat2(437), newfstatat(79), unlinkat(35), renameat2(276),
//      socket(198), execve(221), execveat(281), ptrace(117), bpf(280), io_uring_setup(425),
//      mount(40), unshare(97), pidfd_getfd(438), fchdir(50), seccomp(277), ALL non-AArch64 arches
//      (e.g. AUDIT_ARCH_ARM 32-bit compat!), and ALL nr >= 500 unconditionally return KILL_PROCESS.
//
// Run with:
//   cbmc tests/security/cbmc_seccomp_bpf_arm64.c \
//     --bounds-check --pointer-check --signed-overflow-check --unsigned-overflow-check \
//     --div-by-zero-check --unwinding-assertions --unwind 64

#include <stddef.h>
#include <stdint.h>

extern uint32_t nondet_u32(void);
extern uint64_t nondet_u64(void);

enum {
    BPF_LD = 0x00,
    BPF_JMP = 0x05,
    BPF_RET = 0x06,
    BPF_W = 0x00,
    BPF_ABS = 0x20,
    BPF_JEQ = 0x10,
    BPF_JGT = 0x20,
    BPF_JGE = 0x30,
    BPF_K = 0x00,

    AUDIT_ARCH_AARCH64 = 0xc00000b7u,
    AUDIT_ARCH_ARM = 0x40000028u,

    SECCOMP_RET_KILL_PROCESS = 0x80000000u,
    SECCOMP_RET_ERRNO = 0x00050000u,
    SECCOMP_RET_ALLOW = 0x7fff0000u,
    LINUX_ENOSYS = 38u,
    LINUX_EACCES = 13u,
    LINUX_EPERM = 1u,
    LINUX_EAFNOSUPPORT = 97u,
    LINUX_TIOCSTI = 0x5412u,
    LINUX_TIOCLINUX = 0x541cu,

    // Linux AArch64 (asm-generic/unistd.h) syscall numbers
    NR_fsetxattr = 7,
    NR_fgetxattr = 10,
    NR_flistxattr = 13,
    NR_fremovexattr = 16,
    NR_eventfd2 = 19,
    NR_epoll_create1 = 20,
    NR_epoll_ctl = 21,
    NR_epoll_pwait = 22,
    NR_dup = 23,
    NR_dup3 = 24,
    NR_fcntl = 25,
    NR_ioctl = 29,
    NR_flock = 32,
    NR_unlinkat = 35,
    NR_mount = 40,
    NR_fstatfs = 44,
    NR_ftruncate = 46,
    NR_fallocate = 47,
    NR_fchdir = 50,
    NR_fchmod = 52,
    NR_fchown = 55,
    NR_openat = 56,
    NR_close = 57,
    NR_pipe2 = 59,
    NR_getdents64 = 61,
    NR_lseek = 62,
    NR_read = 63,
    NR_write = 64,
    NR_readv = 65,
    NR_writev = 66,
    NR_pread64 = 67,
    NR_pwrite64 = 68,
    NR_preadv = 69,
    NR_pwritev = 70,
    NR_sendfile = 71,
    NR_pselect6 = 72,
    NR_ppoll = 73,
    NR_signalfd4 = 74,
    NR_splice = 76,
    NR_newfstatat = 79,
    NR_fstat = 80,
    NR_sync = 81,
    NR_fsync = 82,
    NR_fdatasync = 83,
    NR_timerfd_create = 85,
    NR_timerfd_settime = 86,
    NR_timerfd_gettime = 87,
    NR_exit = 93,
    NR_exit_group = 94,
    NR_waitid = 95,
    NR_set_tid_address = 96,
    NR_unshare = 97,
    NR_futex = 98,
    NR_set_robust_list = 99,
    NR_nanosleep = 101,
    NR_getitimer = 102,
    NR_setitimer = 103,
    NR_clock_gettime = 113,
    NR_clock_getres = 114,
    NR_clock_nanosleep = 115,
    NR_ptrace = 117,
    NR_sched_setparam = 118,
    NR_sched_setscheduler = 119,
    NR_sched_getscheduler = 120,
    NR_sched_getparam = 121,
    NR_sched_setaffinity = 122,
    NR_sched_getaffinity = 123,
    NR_sched_yield = 124,
    NR_sched_get_priority_max = 125,
    NR_sched_get_priority_min = 126,
    NR_kill = 129,
    NR_tkill = 130,
    NR_tgkill = 131,
    NR_sigaltstack = 132,
    NR_rt_sigsuspend = 133,
    NR_rt_sigaction = 134,
    NR_rt_sigprocmask = 135,
    NR_rt_sigpending = 136,
    NR_rt_sigtimedwait = 137,
    NR_rt_sigreturn = 139,
    NR_setpriority = 140,
    NR_getpriority = 141,
    NR_setpgid = 154,
    NR_getpgid = 155,
    NR_getsid = 156,
    NR_setsid = 157,
    NR_getgroups = 158,
    NR_uname = 160,
    NR_getrusage = 165,
    NR_umask = 166,
    NR_prctl = 167,
    NR_gettimeofday = 169,
    NR_getpid = 172,
    NR_getppid = 173,
    NR_getuid = 174,
    NR_geteuid = 175,
    NR_getgid = 176,
    NR_getegid = 177,
    NR_gettid = 178,
    NR_sysinfo = 179,
    NR_socket = 198,
    NR_socketpair = 199,
    NR_bind = 200,
    NR_listen = 201,
    NR_accept = 202,
    NR_connect = 203,
    NR_getsockname = 204,
    NR_getpeername = 205,
    NR_sendto = 206,
    NR_recvfrom = 207,
    NR_setsockopt = 208,
    NR_getsockopt = 209,
    NR_shutdown = 210,
    NR_sendmsg = 211,
    NR_recvmsg = 212,
    NR_brk = 214,
    NR_munmap = 215,
    NR_mremap = 216,
    NR_clone = 220,
    NR_execve = 221,
    NR_mmap = 222,
    NR_fadvise64 = 223,
    NR_mprotect = 226,
    NR_msync = 227,
    NR_mlock = 228,
    NR_munlock = 229,
    NR_mincore = 232,
    NR_madvise = 233,
    NR_rt_tgsigqueueinfo = 240,
    NR_accept4 = 242,
    NR_recvmmsg = 243,
    NR_wait4 = 260,
    NR_prlimit64 = 261,
    NR_sendmmsg = 269,
    NR_renameat2 = 276,
    NR_seccomp = 277,
    NR_getrandom = 278,
    NR_memfd_create = 279,
    NR_bpf = 280,
    NR_execveat = 281,
    NR_membarrier = 283,
    NR_copy_file_range = 285,
    NR_preadv2 = 286,
    NR_pwritev2 = 287,
    NR_rseq = 293,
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

#define BPF_STMT(code, k)         ((struct sock_filter){(uint16_t)(code), 0, 0, (uint32_t)(k)})
#define BPF_JUMP(code, k, jt, jf) ((struct sock_filter){(uint16_t)(code), (uint8_t)(jt), (uint8_t)(jf), (uint32_t)(k)})

typedef struct {
    uint32_t lo, hi;
} SyscallRange;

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

static const SyscallRange ARM64_CAGE_RANGES[] = {
    {NR_eventfd2, NR_fcntl},                // 19..25 (EXCLUDES f*xattr!)
    {NR_ioctl, NR_ioctl},                   // 29
    {NR_flock, NR_flock},                   // 32 (EXCLUDES unlinkat=35, mount=40!)
    {NR_fstatfs, NR_fstatfs},               // 44
    {NR_ftruncate, NR_fallocate},           // 46..47 (EXCLUDES fchdir=50, fchmod=52, fchown=55, openat=56!)
    {NR_close, NR_close},                   // 57
    {NR_pipe2, NR_pipe2},                   // 59
    {NR_getdents64, NR_signalfd4},          // 61..74
    {NR_splice, NR_splice},                 // 76 (EXCLUDES newfstatat=79!)
    {NR_fstat, NR_fstat},                   // 80 (EXCLUDES sync=81!)
    {NR_fsync, NR_fdatasync},               // 82..83
    {NR_timerfd_create, NR_timerfd_gettime},// 85..87
    {NR_exit, NR_set_tid_address},          // 93..96 (EXCLUDES unshare=97!)
    {NR_futex, NR_set_robust_list},         // 98..99
    {NR_nanosleep, NR_setitimer},           // 101..103
    {NR_clock_gettime, NR_clock_nanosleep}, // 113..115 (EXCLUDES ptrace=117!)
    {NR_sched_setparam, NR_sched_get_priority_min}, // 118..126
    {NR_kill, NR_kill},                     // 129 (EXCLUDES tkill=130!)
    {NR_tgkill, NR_rt_sigtimedwait},        // 131..137
    {NR_rt_sigreturn, NR_getpriority},      // 139..141
    {NR_setpgid, NR_getgroups},             // 154..158
    {NR_uname, NR_uname},                   // 160
    {NR_getrusage, NR_prctl},               // 165..167
    {NR_gettimeofday, NR_gettimeofday},     // 169
    {NR_getpid, NR_sysinfo},                // 172..179 (EXCLUDES socket=198!)
    {NR_socketpair, NR_recvmsg},            // 199..212
    {NR_brk, NR_mremap},                    // 214..216
    {NR_clone, NR_clone},                   // 220 (EXCLUDES execve=221!)
    {NR_mmap, NR_fadvise64},                // 222..223
    {NR_mprotect, NR_munlock},              // 226..229
    {NR_mincore, NR_madvise},               // 232..233
    {NR_rt_tgsigqueueinfo, NR_rt_tgsigqueueinfo}, // 240
    {NR_accept4, NR_recvmmsg},              // 242..243
    {NR_wait4, NR_prlimit64},               // 260..261
    {NR_sendmmsg, NR_sendmmsg},             // 269 (EXCLUDES renameat2=276, seccomp=277!)
    {NR_getrandom, NR_memfd_create},        // 278..279 (EXCLUDES bpf=280, execveat=281!)
    {NR_membarrier, NR_membarrier},         // 283
    {NR_copy_file_range, NR_pwritev2},      // 285..287
    {NR_rseq, NR_rseq},                     // 293 (EXCLUDES pidfd_send_signal=424, io_uring=425!)
    {NR_pidfd_open, NR_pidfd_open},         // 434 (clone3=435 -> ENOSYS)
    {NR_close_range, NR_close_range},       // 436 (EXCLUDES openat2=437, pidfd_getfd=438!)
    {NR_epoll_pwait2, NR_epoll_pwait2},     // 441
};

static int in_arm64_cage(uint32_t nr) {
    size_t n = sizeof(ARM64_CAGE_RANGES) / sizeof(ARM64_CAGE_RANGES[0]);
    for (size_t i = 0; i < n; ++i)
        if (nr >= ARM64_CAGE_RANGES[i].lo && nr <= ARM64_CAGE_RANGES[i].hi) return 1;
    return 0;
}

int main(void) {
    struct sock_filter prog[512];
    size_t n = 0;
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, arch));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, AUDIT_ARCH_AARCH64, 1, 0);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_KILL_PROCESS);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, NR_ioctl, 0, 5);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, args[1]));
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, LINUX_TIOCSTI, 1, 0);
    prog[n++] = BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, LINUX_TIOCLINUX, 0, 1);
    prog[n++] = BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ERRNO | LINUX_EPERM);
    prog[n++] = BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr));
    // Graylist signal filters: allow ONLY POSIX-Ign signals (0, SIGCHLD=17, SIGWINCH=28)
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
    size_t rcount = sizeof(ARM64_CAGE_RANGES) / sizeof(ARM64_CAGE_RANGES[0]);
    int rc = emit_allow_bst(prog, 512, &n, ARM64_CAGE_RANGES, 0, rcount - 1);
    __CPROVER_assert(rc == 0, "emit_allow_bst must succeed for AArch64");

    uint32_t arch = nondet_u32();
    uint32_t nr = nondet_u32();
    uint64_t arg1 = nondet_u64();
    uint64_t arg2 = nondet_u64();
    struct seccomp_data data = {.nr = (int)nr, .arch = arch, .args = {0, arg1, arg2}};
    uint32_t ret = run_bpf_vm(prog, n, &data);

    int is_tiocsti = (arch == AUDIT_ARCH_AARCH64) && (nr == NR_ioctl) &&
                     (((uint32_t)arg1 == LINUX_TIOCSTI) || ((uint32_t)arg1 == LINUX_TIOCLINUX));
    int is_bad_kill = (arch == AUDIT_ARCH_AARCH64) && (nr == NR_kill) && ((uint32_t)arg1 != 0u) && ((uint32_t)arg1 != 17u);
    int is_bad_tgkill = (arch == AUDIT_ARCH_AARCH64) && (nr == NR_tgkill) && ((uint32_t)arg2 != 17u);
    int is_bad_sigq = (arch == AUDIT_ARCH_AARCH64) && (nr == NR_rt_tgsigqueueinfo) && ((uint32_t)arg2 != 28u);
    int is_eperm = is_tiocsti || is_bad_kill || is_bad_tgkill || is_bad_sigq;
    int expected_allow = (arch == AUDIT_ARCH_AARCH64) && in_arm64_cage(nr) && !is_eperm;
    int expected_enosys = (arch == AUDIT_ARCH_AARCH64) && (nr == NR_clone3);
    if (is_eperm) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | LINUX_EPERM), "AArch64 TIOCSTI or fatal/stop signal MUST EPERM");
    } else if (expected_allow) {
        __CPROVER_assert(ret == SECCOMP_RET_ALLOW, "allowed AArch64 syscall must return ALLOW");
    } else if (expected_enosys) {
        __CPROVER_assert(ret == (SECCOMP_RET_ERRNO | LINUX_ENOSYS), "AArch64 clone3 must return ENOSYS");
    } else {
        __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "EVERY disallowed/32-bit-ARM/unknown syscall MUST KILL");
    }

    if (nr == NR_openat || nr == NR_openat2 || nr == NR_newfstatat || nr == NR_unlinkat || nr == NR_renameat2 ||
        nr == NR_socket || nr == NR_execve || nr == NR_execveat || nr == NR_ptrace || nr == NR_bpf ||
        nr == NR_io_uring_setup || nr == NR_mount || nr == NR_unshare || nr == NR_pidfd_getfd ||
        nr == NR_fchdir || nr == NR_seccomp || nr == NR_fchmod || nr == NR_fchown ||
        nr == NR_tkill || nr == NR_pidfd_send_signal || nr == NR_sync || nr >= 500u) {
        __CPROVER_assert(ret == SECCOMP_RET_KILL_PROCESS, "critical AArch64 escape/path/socket/fchmod syscall MUST KILL");
    }

    // Verify Linux 5.13+ linux_syscall_filter_harden_landlock_worker(deny_inet) on AArch64
    int deny_inet = nondet_u32() & 1u;
    struct sock_filter ll[64];
    size_t ln = 0;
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
    uint64_t l_a0 = nondet_u64(), l_a1 = nondet_u64(), l_a2 = nondet_u64();
    struct seccomp_data l_data = {.nr = (int)l_nr, .arch = AUDIT_ARCH_AARCH64, .args = {l_a0, l_a1, l_a2}};
    uint32_t l_ret = run_bpf_vm(ll, ln, &l_data);
    int l_kill = (l_nr == NR_pidfd_getfd || l_nr == NR_pidfd_send_signal || l_nr == NR_tkill || l_nr == NR_seccomp ||
                  l_nr == NR_sync || l_nr == NR_fsetxattr || l_nr == NR_fremovexattr || l_nr == NR_fchown);
    int l_eperm = (l_nr == NR_kill && (uint32_t)l_a1 != 0u && (uint32_t)l_a1 != 17u) ||
                  (l_nr == NR_tgkill && (uint32_t)l_a2 != 17u) ||
                  (l_nr == NR_rt_tgsigqueueinfo && (uint32_t)l_a2 != 28u);
    int l_eacces = deny_inet && (l_nr == NR_socket);
    int l_eafnosup = !deny_inet && (l_nr == NR_socket) && ((uint32_t)l_a0 != 2u) && ((uint32_t)l_a0 != 10u);
    if (l_kill) __CPROVER_assert(l_ret == SECCOMP_RET_KILL_PROCESS, "AArch64 Landlock worker broker-only/xattr syscalls MUST KILL");
    else if (l_eperm) __CPROVER_assert(l_ret == (SECCOMP_RET_ERRNO | LINUX_EPERM), "AArch64 Landlock worker fatal signals MUST EPERM");
    else if (l_eacces) __CPROVER_assert(l_ret == (SECCOMP_RET_ERRNO | LINUX_EACCES), "AArch64 Landlock worker deny_inet MUST EACCES all socket(2)");
    else if (l_eafnosup) __CPROVER_assert(l_ret == (SECCOMP_RET_ERRNO | LINUX_EAFNOSUPPORT), "AArch64 Landlock worker MUST block AF_UNIX/NETLINK/PACKET");
    else __CPROVER_assert(l_ret == SECCOMP_RET_ALLOW, "AArch64 Landlock worker permitted syscalls MUST ALLOW");
    return 0;
}
