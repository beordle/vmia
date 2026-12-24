// The system calls of a 32-bit program in a 64-bit process, as Linux's CONFIG_COMPAT answers them
// (refactor/57-ia32.md, 58-aarch32.md): what every 32-bit ABI shares, as Linux's kernel/compat.c and
// fs/compat*.c do, apart from each ABI's table (core/syscall_ia32.c, core/syscall_aarch32.c), as
// Linux's arch/*/ keep theirs.
//
// A compat call runs as a call of the process's own machine, its native one (IA-32's as x86-64's,
// AArch32's as AArch64's), under that call's lock class. A converter (Linux's compat_sys_*) takes
// the 32-bit structures in, gives the native call its own on the guest's stack below the stack
// pointer (where Linux's compat_alloc_user_space put them), and converts what the call wrote back.
// What differs between the 32-bit ABIs is a CompatAbi: which native calls, its struct stat64 and
// struct flock64, where its 64-bit arguments lie. Nothing here knows a host.
#ifndef VMIA_CORE_SYSCALL_COMPAT_H
#define VMIA_CORE_SYSCALL_COMPAT_H

#include "core/guest.h"

#include <stddef.h>
#include <stdint.h>

struct KernelTask;

// ---- What the rest of core/ asks of the compat ABIs -------------------------------------------------

// Whether `machine` is a 32-bit ABI a 64-bit process runs (GUEST_I386, GUEST_AARCH32).
int kernel_compat_machine(GuestMachine machine);
// The machine whose calls a compat ABI's are (x86-64 for IA-32, AArch64 for AArch32); `machine` itself
// for any other.
GuestMachine kernel_compat_native_machine(GuestMachine machine);
// The native call the compat ABI's `number` is (its lock class, its trace category, how it
// restarts), or UINT64_MAX; `number` itself for a machine that is not a compat one.
uint64_t kernel_compat_native_number(GuestMachine machine, uint64_t number);
// The compat ABI's name for `number`, or NULL.
const char *kernel_compat_syscall_name(GuestMachine machine, uint64_t number);

// ---- The native calls the shared converters make ----------------------------------------------------
//
// X(name, x86-64's number, AArch64's): each by name, so that a converter names the call and the
// CompatAbi the number. NONE: the machine has no such call (AArch64 has no stat, select or utimes;
// the converter then makes the one it has, as Linux's own implementation of the call does).
#define COMPAT_NATIVE_CALLS(X)                                                                            \
    X(LSEEK, 8, 62) X(MMAP, 9, 222) X(PREAD64, 17, 67) X(PWRITE64, 18, 68) X(READV, 19, 65)               \
    X(WRITEV, 20, 66) X(SELECT, 23, NONE) X(NANOSLEEP, 35, 101) X(GETITIMER, 36, 102)                    \
    X(SETITIMER, 38, 103) X(SENDFILE, 40, 71) X(SENDMSG, 46, 211) X(RECVMSG, 47, 212)                     \
    X(SETSOCKOPT, 54, 208) X(GETSOCKOPT, 55, 209) X(EXECVE, 59, 221) X(WAIT4, 61, 260)                    \
    X(SHMCTL, 31, 195) X(SEMCTL, 66, 191) X(MSGSND, 69, 189) X(MSGRCV, 70, 188) X(MSGCTL, 71, 187)       \
    X(FCNTL, 72, 25) X(TRUNCATE, 76, 45) X(FTRUNCATE, 77, 46) X(GETTIMEOFDAY, 96, 169)                    \
    X(GETRLIMIT, 97, 163) X(GETRUSAGE, 98, 165) X(SYSINFO, 99, 179) X(TIMES, 100, 153)                    \
    X(RT_SIGACTION, 13, 134) X(RT_SIGPROCMASK, 14, 135) X(RT_SIGPENDING, 127, 136)                        \
    X(RT_SIGTIMEDWAIT, 128, 137) X(RT_SIGQUEUEINFO, 129, 138) X(RT_SIGSUSPEND, 130, 133)                  \
    X(SIGALTSTACK, 131, 132) X(STATFS, 137, 43) X(FSTATFS, 138, 44) X(SCHED_RR_GET_INTERVAL, 148, 127)   \
    X(PRCTL, 157, 167) X(SETRLIMIT, 160, 164) X(SETTIMEOFDAY, 164, 170) X(READAHEAD, 187, 213)          \
    X(FUTEX, 202, 98) X(GETDENTS64, 217, 61) X(SEMTIMEDOP, 220, 192) X(FADVISE64, 221, 223)              \
    X(TIMER_CREATE, 222, 107) X(TIMER_SETTIME, 223, 110) X(TIMER_GETTIME, 224, 108)                       \
    X(CLOCK_SETTIME, 227, 112) X(CLOCK_GETTIME, 228, 113) X(CLOCK_GETRES, 229, 114)                       \
    X(CLOCK_NANOSLEEP, 230, 115) X(UTIMES, 235, NONE) X(WAITID, 247, 95) X(FUTIMESAT, 261, NONE)          \
    X(STAT, 4, NONE) X(FSTAT, 5, 80) X(LSTAT, 6, NONE) X(NEWFSTATAT, 262, 79) X(PSELECT6, 270, 72)        \
    X(PPOLL, 271, 73) X(SYNC_FILE_RANGE, 277, 84) X(VMSPLICE, 278, 75) X(UTIMENSAT, 280, 88)             \
    X(FALLOCATE, 285, 47) X(TIMERFD_SETTIME, 286, 86) X(TIMERFD_GETTIME, 287, 87) X(PREADV, 295, 69)     \
    X(PWRITEV, 296, 70) X(RT_TGSIGQUEUEINFO, 297, 240) X(RECVMMSG, 299, 243) X(SENDMMSG, 307, 269)        \
    X(PROCESS_VM_READV, 310, 270) X(PROCESS_VM_WRITEV, 311, 271) X(SECCOMP, 317, 277)                     \
    X(EXECVEAT, 322, 281) X(PREADV2, 327, 286) X(PWRITEV2, 328, 287) X(PIDFD_SEND_SIGNAL, 424, 424)

#define COMPAT_NATIVE_ENUM(name, x86, a64) COMPAT_NR_##name,
typedef enum { COMPAT_NATIVE_CALLS(COMPAT_NATIVE_ENUM) COMPAT_NATIVE_COUNT } CompatNative;
#undef COMPAT_NATIVE_ENUM
enum { COMPAT_NO_CALL = 0xffff };

// The native numbers of COMPAT_NATIVE_CALLS, COMPAT_NO_CALL where the machine has none.
extern const uint16_t compat_native_x86_64[COMPAT_NATIVE_COUNT];
extern const uint16_t compat_native_aarch64[COMPAT_NATIVE_COUNT];

// ---- One call ------------------------------------------------------------------------------------

typedef struct CompatAbi CompatAbi;

typedef struct CompatCall {
    struct KernelTask *task;
    const GuestSyscall *call; // the compat ABI's
    const GuestMemory *memory;
    const CompatAbi *abi;
    uint64_t a[6];            // its arguments, zero-extended (sign-extended where its entry says)
    uint64_t scratch;         // the lowest scratch byte taken so far (0: none yet)
} CompatCall;

typedef GuestSyscallResult (*CompatConvert)(CompatCall *c);

// A struct stat as the native call wrote it, whichever its layout (x86-64's, AArch64's).
typedef struct {
    uint64_t dev, ino, nlink, rdev;
    uint32_t mode, uid, gid;
    int64_t size, blksize, blocks;
    int64_t atime, atime_nsec, mtime, mtime_nsec, ctime, ctime_nsec;
} CompatStat;

// One number of a compat ABI's table.
typedef struct {
    uint16_t native;       // the native call, plus one (0: the number is not dispatched)
    uint8_t sign;          // the arguments sign-extended (bit i: argument i), as Linux's native handlers
                           // truncate ints (descriptors, pids, signals, AT_FDCWD)
    CompatConvert convert; // the converter, Linux's compat_sys_*; NULL: the native call itself
} CompatEntry;

// What one 32-bit ABI is.
struct CompatAbi {
    GuestMachine machine; // its own (GuestSyscall.abi, seccomp's arch, --trace's names)
    GuestMachine native;  // the machine whose calls it runs as
    // That machine's calls without the locks, seccomp and tracing around them (core/syscall.c):
    // the caller holds what the entry's class asks for.
    GuestSyscallResult (*dispatch)(struct KernelTask *task, const GuestSyscall *call);
    const uint16_t *numbers; // COMPAT_NATIVE_CALLS in the native numbering
    const CompatEntry *table;
    const char *const *names;
    size_t count;            // of table and names
    // The numbers past the table (ARM's private calls, from 0x0f0000): the entry of `number` and its
    // name, or NULL. Optional.
    const CompatEntry *(*beyond)(uint64_t number, const char **name);
    // Its struct stat64 (arch/*/include/uapi/asm/stat.h), written at `out` from `s`: its size.
    size_t (*stat64_encode)(const CompatStat *s, unsigned char out[128]);
    // Its struct flock64 is IA-32's packed one (24 bytes; Linux's __ARCH_COMPAT_FLOCK64_PACK), not
    // the naturally aligned one (32 bytes) of ARM's EABI.
    uint8_t flock64_packed;
    // Its 64-bit arguments lie in an even pair of registers (r0/r1, r2/r3, r4/r5), the odd one
    // before such a pair left out: ARM's EABI. IA-32's take the next two words wherever they are.
    uint8_t pair_aligned;
};

// core/syscall.c's calls of each native machine, without the locks, seccomp and tracing around
// them: the caller holds what the call's entry asks for (CompatAbi.dispatch).
GuestSyscallResult kernel_x86_64_dispatch(struct KernelTask *task, const GuestSyscall *call);
GuestSyscallResult kernel_aarch64_dispatch(struct KernelTask *task, const GuestSyscall *call);

// Answers compat call `call` of `abi` (number and arguments the ABI's, the arguments the low 32
// bits of each register): its converter or its native call, with KernelTask.compat_call set.
GuestSyscallResult kernel_compat_dispatch(const CompatAbi *abi, struct KernelTask *task, const GuestSyscall *call);

// ---- What converters are made of ---------------------------------------------------------------

static inline GuestSyscallResult compat_value(int64_t v) { return (GuestSyscallResult){.value = v}; }
// The call did not complete with a result to convert: an error, a park, an end.
static inline int compat_failed(GuestSyscallResult r) { return r.exited || r.value < 0; }
static inline uint64_t compat_join(uint64_t low, uint64_t high) {
    return (uint32_t)low | (uint64_t)(uint32_t)high << 32;
}
static inline uint64_t compat_sx(uint64_t value) { return (uint64_t)(int64_t)(int32_t)value; }

// Native call `number` (the native machine's own numbering).
GuestSyscallResult compat_native(CompatCall *c, uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2,
                                 uint64_t a3, uint64_t a4, uint64_t a5);
// Native call `which` (ENOSYS where the native machine has none).
GuestSyscallResult compat_sys(CompatCall *c, CompatNative which, uint64_t a0, uint64_t a1, uint64_t a2,
                              uint64_t a3, uint64_t a4, uint64_t a5);
// Whether the native machine has call `which`.
int compat_has(const CompatCall *c, CompatNative which);
// `size` bytes of the guest's stack below its stack pointer, 16-byte aligned, for a native structure
// the call reads or writes; 0 when the stack has no room (the call fails with EFAULT).
uint64_t compat_scratch(CompatCall *c, size_t size);
int compat_in(CompatCall *c, uint64_t address, void *out, size_t size);
int compat_out(CompatCall *c, uint64_t address, const void *bytes, size_t size);
// A structure into scratch: its address, or 0 (EFAULT).
uint64_t compat_put(CompatCall *c, const void *bytes, size_t size);
// The 64-bit argument that starts at register *slot, as the ABI places it (CompatAbi.pair_aligned);
// *slot moves past it.
uint64_t compat_arg64(CompatCall *c, int *slot);

// Converters for what is not a call of its own (socketcall's and ipc's subcalls, IA-32's waitpid).
int compat_timespec_in(CompatCall *c, uint64_t from, uint64_t *to);
int compat_timespec_out(CompatCall *c, uint64_t wide_at, uint64_t to);
int compat_timeval_in(CompatCall *c, uint64_t from, uint64_t *to, size_t count);
int compat_timeval_out(CompatCall *c, uint64_t wide_at, uint64_t to, size_t count);
int compat_iovec_in(CompatCall *c, uint64_t from, uint64_t count, uint64_t *to);
uint64_t compat_fprog_in(CompatCall *c, uint64_t from);
GuestSyscallResult compat_select(CompatCall *c, int pselect, int time64);
GuestSyscallResult compat_wait4(CompatCall *c, uint64_t pid, uint64_t status, uint64_t options, uint64_t usage);
GuestSyscallResult compat_sendmsg(CompatCall *c, uint64_t fd, uint64_t message, uint64_t flags);
GuestSyscallResult compat_recvmsg(CompatCall *c, uint64_t fd, uint64_t message, uint64_t flags);
GuestSyscallResult compat_mmsg(CompatCall *c, uint64_t fd, uint64_t vector, uint64_t count, uint64_t flags,
                               uint64_t timeout, int receiving, int time64);
GuestSyscallResult compat_setsockopt(CompatCall *c, uint64_t fd, uint64_t level, uint64_t name, uint64_t value_at,
                                     uint64_t length);
GuestSyscallResult compat_getsockopt(CompatCall *c, uint64_t fd, uint64_t level, uint64_t name, uint64_t value_at,
                                     uint64_t length_at);
// semctl, msgctl, shmctl (`kind` 's', 'm', 'h').
GuestSyscallResult compat_ipcctl(CompatCall *c, char kind, uint64_t id, uint64_t semnum, uint64_t cmd_raw,
                                 uint64_t buffer);
GuestSyscallResult compat_msgsnd(CompatCall *c, uint64_t id, uint64_t message, uint64_t size, uint64_t flags);
GuestSyscallResult compat_msgrcv(CompatCall *c, uint64_t id, uint64_t message, uint64_t size, uint64_t type,
                                 uint64_t flags);
GuestSyscallResult compat_semtimedop(CompatCall *c, uint64_t id, uint64_t ops, uint64_t count, uint64_t timeout);

// ---- Linux's compat_sys_*, the same in every 32-bit ABI --------------------------------------------
//
// Each reads its arguments from CompatCall.a where Linux's compat call has them.
#define COMPAT_SHARED_CONVERTERS(X)                                                                        \
    X(gettimeofday) X(settimeofday) X(nanosleep) X(clock_nanosleep) X(clock_settime) X(clock_gettime)    \
    X(clock_getres) X(sched_rr_get_interval) X(setitimer) X(getitimer) X(timer_create) X(timer_settime)   \
    X(timer_gettime) X(timerfd_settime) X(timerfd_gettime) X(times) X(utimes) X(futimesat) X(utimensat)  \
    X(futex) X(futex_time64)                                                                              \
    X(newstat) X(newlstat) X(newfstat) X(stat64) X(lstat64) X(fstat64) X(fstatat64)                       \
    X(statfs) X(fstatfs) X(statfs64) X(fstatfs64) X(lseek) X(llseek) X(getdents) X(fcntl) X(fcntl64)    \
    X(readv) X(writev) X(preadv) X(pwritev) X(preadv2) X(pwritev2) X(vmsplice) X(process_vm_readv)       \
    X(process_vm_writev) X(sendfile) X(pread64) X(pwrite64) X(truncate) X(ftruncate) X(truncate64)       \
    X(ftruncate64) X(readahead) X(fallocate) X(mmap2) X(newselect) X(pselect6) X(pselect6_time64)        \
    X(ppoll)                                                                                              \
    X(sigaction) X(rt_sigaction) X(sigprocmask) X(sigsuspend) X(sigpending) X(sigaltstack)              \
    X(rt_sigtimedwait) X(rt_sigtimedwait_time64) X(rt_sigqueueinfo) X(rt_tgsigqueueinfo)                  \
    X(pidfd_send_signal) X(sigreturn) X(rt_sigreturn)                                                     \
    X(wait4) X(waitid) X(getrusage) X(getrlimit) X(setrlimit) X(sysinfo) X(execve) X(execveat) X(prctl)  \
    X(seccomp)                                                                                            \
    X(sendmsg) X(recvmsg) X(sendmmsg) X(recvmmsg) X(recvmmsg_time64) X(setsockopt) X(getsockopt)        \
    X(semctl) X(shmctl) X(msgctl) X(msgsnd) X(msgrcv) X(semtimedop)

#define COMPAT_SHARED_DECLARE(name) GuestSyscallResult compat_sys_##name(CompatCall *c);
COMPAT_SHARED_CONVERTERS(COMPAT_SHARED_DECLARE)
#undef COMPAT_SHARED_DECLARE

#endif
