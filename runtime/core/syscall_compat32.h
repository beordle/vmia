// The system calls of 32-bit programs (refactor/57-ia32.md, refactor/58-arm32.md): each number of
// IA-32's and ARM's tables is the x86-64 call that does the same, with its structures converted.
#ifndef VMIA_CORE_SYSCALL_COMPAT32_H
#define VMIA_CORE_SYSCALL_COMPAT32_H

#include "core/guest.h"

struct KernelTask;

typedef struct KernelCompat32 KernelCompat32;

// One call on its way through a converter.
typedef struct {
    const KernelCompat32 *abi;
    struct KernelTask *task;
    const GuestSyscall *call; // the program's
    const GuestMemory *memory;
    uint64_t a[6];            // its arguments, zero-extended
    uint64_t scratch;         // the lowest scratch byte taken so far (0: none yet)
} Compat32;

// The calls whose structures or arguments core/syscall_compat32.c converts, for either table.
typedef enum {
    COMPAT32_AS_IT_IS,
    COMPAT32_waitpid, COMPAT32_execve, COMPAT32_time, COMPAT32_lseek, COMPAT32_times, COMPAT32_fcntl,
    COMPAT32_sigaction, COMPAT32_sigsuspend, COMPAT32_sigpending, COMPAT32_setrlimit, COMPAT32_getrlimit,
    COMPAT32_getrusage, COMPAT32_gettimeofday, COMPAT32_settimeofday, COMPAT32_mmap, COMPAT32_truncate,
    COMPAT32_ftruncate, COMPAT32_statfs, COMPAT32_fstatfs, COMPAT32_socketcall, COMPAT32_setitimer,
    COMPAT32_getitimer, COMPAT32_stat, COMPAT32_lstat, COMPAT32_fstat, COMPAT32_wait4, COMPAT32_sysinfo,
    COMPAT32_ipc, COMPAT32_sigreturn, COMPAT32_clone, COMPAT32_sigprocmask, COMPAT32__llseek,
    COMPAT32_getdents, COMPAT32__newselect, COMPAT32_readv, COMPAT32_writev, COMPAT32_sched_rr_get_interval,
    COMPAT32_nanosleep, COMPAT32_prctl, COMPAT32_rt_sigreturn, COMPAT32_rt_sigaction,
    COMPAT32_rt_sigtimedwait, COMPAT32_rt_sigqueueinfo, COMPAT32_pread64, COMPAT32_pwrite64,
    COMPAT32_sigaltstack, COMPAT32_sendfile, COMPAT32_ugetrlimit, COMPAT32_mmap2, COMPAT32_truncate64,
    COMPAT32_ftruncate64, COMPAT32_stat64, COMPAT32_lstat64, COMPAT32_fstat64, COMPAT32_fcntl64,
    COMPAT32_readahead, COMPAT32_futex, COMPAT32_fadvise64, COMPAT32_timer_create, COMPAT32_timer_settime,
    COMPAT32_timer_gettime, COMPAT32_clock_settime, COMPAT32_clock_gettime, COMPAT32_clock_getres,
    COMPAT32_clock_nanosleep, COMPAT32_statfs64, COMPAT32_fstatfs64, COMPAT32_utimes,
    COMPAT32_waitid, COMPAT32_futimesat, COMPAT32_fstatat64, COMPAT32_pselect6, COMPAT32_ppoll,
    COMPAT32_vmsplice, COMPAT32_utimensat, COMPAT32_fallocate,
    COMPAT32_timerfd_settime, COMPAT32_timerfd_gettime, COMPAT32_preadv, COMPAT32_pwritev,
    COMPAT32_rt_tgsigqueueinfo, COMPAT32_recvmmsg, COMPAT32_sendmmsg, COMPAT32_seccomp, COMPAT32_execveat,
    COMPAT32_getsockopt, COMPAT32_setsockopt, COMPAT32_sendmsg, COMPAT32_recvmsg, COMPAT32_semctl, COMPAT32_semtimedop,
    COMPAT32_shmctl, COMPAT32_msgsnd, COMPAT32_msgrcv, COMPAT32_msgctl, COMPAT32_pselect6_time64,
    COMPAT32_recvmmsg_time64, COMPAT32_futex_time64, COMPAT32_pidfd_send_signal, COMPAT32_utime,
    COMPAT32_select, COMPAT32_process_vm_readv, COMPAT32_process_vm_writev, COMPAT32_preadv2,
    COMPAT32_pwritev2, COMPAT32_rt_sigtimedwait_time64,
} Compat32Call;

typedef struct {
    const char *name;
    uint16_t native;                       // the x86-64 call, plus one (0: the number is not dispatched)
    uint8_t convert;                       // a Compat32Call
    uint8_t sign;                          // the arguments sign-extended
    GuestSyscallResult (*own)(Compat32 *); // the ABI's own converter
} Compat32Entry;

enum { COMPAT32_NUMBERS = 467 };

// One 32-bit ABI: its table, and where its structures differ from the other's.
struct KernelCompat32 {
    const Compat32Entry *calls; // COMPAT32_NUMBERS of them
    // Calls above the table (ARM's __ARM_NR_*): `private_count` from number `private_first`.
    const Compat32Entry *private_calls;
    uint32_t private_first, private_count;
    // 64-bit values are aligned to 8 bytes: in structures, and in the registers of arguments, where
    // one takes an even register and the next (ARM's EABI; IA-32's are aligned to 4).
    uint8_t aligned;
    GuestMachine open_flags; // whose O_* values (kernel_open_flags_from_arch)
};
extern const KernelCompat32 kernel_compat32_ia32; // core/syscall_ia32.c
extern const KernelCompat32 kernel_compat32_arm;  // core/syscall_arm.c

// A table's rows. SAME: the x86-64 call, its arguments zero-extended but those in the `mask` (bit i:
// argument i), sign-extended. CONV: the shared converter of that name answers it, under the lock
// class of the x86-64 call. OWN: a converter of the ABI's own file.
#define COMPAT32_SAME(nr, call, number, mask) [nr] = {.name = #call, .native = (uint16_t)((number) + 1), .sign = (uint8_t)(mask)},
#define COMPAT32_CONV(nr, call, number) [nr] = {.name = #call, .native = (uint16_t)((number) + 1), .convert = COMPAT32_##call},
#define COMPAT32_OWN(nr, call, number, function) [nr] = {.name = #call, .native = (uint16_t)((number) + 1), .own = (function)},

// The ABI whose programs' system calls have `machine` (GuestSyscall.abi), or NULL: a 64-bit one.
const KernelCompat32 *kernel_compat32(GuestMachine machine);
// Of `machine`, GUEST_I386 or GUEST_ARM: the x86-64 call `number` is (its lock class, its trace
// category), or UINT64_MAX; and its name, or NULL.
uint64_t kernel_compat32_x86_number(GuestMachine machine, uint64_t number);
const char *kernel_compat32_name(GuestMachine machine, uint64_t number);

// Answers IA-32's or ARM's call `call` (its number that ABI's, its arguments the low 32 bits of each).
GuestSyscallResult kernel_ia32_dispatch(struct KernelTask *task, const GuestSyscall *call);
GuestSyscallResult kernel_arm_dispatch(struct KernelTask *task, const GuestSyscall *call);

// core/syscall.c's x86-64 calls, without the locks, seccomp and tracing around them: the caller
// holds what the call's entry asks for.
GuestSyscallResult kernel_x86_64_dispatch(struct KernelTask *task, const GuestSyscall *call);

// For the converters: the x86-64 call; guest memory in and out (0 or -EFAULT); `size` bytes of the
// guest's stack below its stack pointer, 16-byte aligned, for a structure the x86-64 call reads or
// writes (0 when the stack has no room: EFAULT); and a structure into such bytes (its address, or 0).
GuestSyscallResult compat32_x86(Compat32 *c, uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3,
                                uint64_t a4, uint64_t a5);
int compat32_in(Compat32 *c, uint64_t address, void *out, size_t size);
int compat32_out(Compat32 *c, uint64_t address, const void *bytes, size_t size);
uint64_t compat32_scratch(Compat32 *c, size_t size);
uint64_t compat32_put(Compat32 *c, const void *bytes, size_t size);

#endif
