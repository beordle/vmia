// AArch32's system call table (core/syscall_aarch32.c, refactor/58-aarch32.md section 4): ARM's EABI
// numbers as arm64's CONFIG_COMPAT makes them AArch64's calls. There is no AArch32 executor yet, so
// the calls are synthetic: a GuestSyscall as the front end will hand one over (r7, r0..r5), answered
// by the ARM table, whose native calls a recorder stands in for (CompatAbi.dispatch), and the
// private calls, ENOSYS and the lock classes through linux_aarch32_syscall itself.
//
// What each call must become is Linux's: arch/arm/tools/syscall.tbl for the numbers,
// arch/arm64/kernel/sys32.c for the argument orders (aarch32_fadvise64_64, aarch32_sync_file_range2,
// arg_u64 of an even register pair, aarch32_mmap2, aarch32_statfs64), arch/arm/include/uapi/asm/stat.h
// for struct stat64, include/uapi/asm-generic/fcntl.h for the EABI's struct flock64 (no
// __ARCH_FLOCK64_PAD packing) and arch/arm64/kernel/sys_compat.c for the private calls.

#include "check.h"
#include "linux_errno.h"
#include "guest.h"
#include "abi/guest_abi.h"
#include "core/abi_wire.h"
#include "core/event/kernel_lock.h"
#include "core/host.h"
#include "core/syscall_aarch32.h"
#include "core/task/exec_hooks.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"
#include "syscall_table.h"

#include <stddef.h>
#include <string.h>
#include <sys/mman.h>

#ifndef MAP_FIXED_NOREPLACE
#define MAP_FIXED_NOREPLACE 0x100000
#endif

// The guest's memory: AArch32 addresses are 32 bits, so the arena lies below 4 GiB (guest addresses
// are host ones here). [base, base + CODE) is readable, writable and executable, the stack at its
// top; a hole; then a page the guest may not read.
enum { ARENA = 0x100000, CODE = 0x80000, NOREAD = 0x90000 };
static unsigned char *base;
static GuestRegion regions[2];
static GuestMemory memory;
static KernelProcess process;
static uint64_t sp_value;
static unsigned char regs_storage[16];
static GuestContext *const regs = (GuestContext *)(void *)regs_storage;

static uint64_t stack_pointer(const GuestContext *context) {
    (void)context;
    return sp_value;
}
static const GuestAbi arm_abi = {.machine = GUEST_AARCH32, .stack_pointer = stack_pointer};

static uint64_t at(size_t offset) { return (uint64_t)(uintptr_t)(base + offset); }

static int arena_init(void) {
    for (uintptr_t hint = 0x20000000; hint < 0xf0000000u; hint += 0x10000000) {
        void *p = mmap((void *)hint, ARENA, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_FIXED_NOREPLACE,
                       -1, 0);
        if (p == MAP_FAILED) continue;
        if ((uintptr_t)p + ARENA > UINT32_MAX) {
            munmap(p, ARENA);
            continue;
        }
        base = p;
        break;
    }
    if (!base) {
        fprintf(stderr, "no memory below 4 GiB for the AArch32 guest's arena\n");
        return -1;
    }
    regions[0] = (GuestRegion){.start = {at(0)}, .size = CODE, .permissions = GUEST_READ | GUEST_WRITE | GUEST_EXEC};
    regions[1] = (GuestRegion){.start = {at(NOREAD)}, .size = 4096, .permissions = 0};
    memory = (GuestMemory){.regions = regions, .region_count = 2, .page_size = 4096};
    sp_value = at(CODE);
    return 0;
}

// ---- The native calls, recorded ----------------------------------------------------------------

typedef struct {
    uint64_t number, args[6];
} Native;
static Native natives[8];
static size_t native_count;
static int64_t getpriority_answer = 20; // nice 0

// struct stat as AArch64's newfstatat and fstat write it, with values each field of ARM's stat64 is
// checked against.
static const LinuxStatAArch64 native_stat = {
    .st_dev = 0x0000000800000801ull, .st_ino = 0x123456789abcull, .st_mode = 0100644, .st_nlink = 3,
    .st_uid = 1000, .st_gid = 1001, .st_rdev = 0x0000000000000503ull, .st_size = 0x1122334455ll,
    .st_blksize = 4096, .st_blocks = 0x2000000001ll, .st_atime_sec = 1700000001, .st_atime_nsec = 11,
    .st_mtime_sec = 1700000002, .st_mtime_nsec = 22, .st_ctime_sec = 1700000003, .st_ctime_nsec = 33,
};

static GuestSyscallResult record_native(KernelTask *task, const GuestSyscall *call) {
    (void)task;
    if (native_count < sizeof(natives) / sizeof(natives[0])) {
        natives[native_count].number = call->number;
        memcpy(natives[native_count].args, call->args, sizeof(call->args));
    }
    ++native_count;
    switch (call->number) {
    case 79: memcpy((void *)(uintptr_t)call->args[2], &native_stat, sizeof(native_stat)); break; // newfstatat
    case 80: memcpy((void *)(uintptr_t)call->args[1], &native_stat, sizeof(native_stat)); break; // fstat
    case 141: return (GuestSyscallResult){.value = getpriority_answer};                          // getpriority
    case 44: {                                                                                     // fstatfs
        LinuxStatfs s = {.f_type = 0x01021994, .f_bsize = 4096, .f_blocks = 0x100000000ull, .f_namelen = 255};
        memcpy((void *)(uintptr_t)call->args[1], &s, sizeof(s));
        break;
    }
    default: break;
    }
    return (GuestSyscallResult){.value = 0};
}

static CompatAbi recorder;
static KernelTask task;

// ARM's call `number` with r0..r5, through the ARM table with the recorder for AArch64's calls.
static int64_t arm(uint64_t number, uint64_t r0, uint64_t r1, uint64_t r2, uint64_t r3, uint64_t r4, uint64_t r5) {
    native_count = 0;
    memset(natives, 0, sizeof(natives));
    GuestSyscall call = {.number = number, .args = {r0, r1, r2, r3, r4, r5}, .abi = GUEST_AARCH32, .regs = regs};
    GuestSyscallResult result = kernel_compat_dispatch(&recorder, &task, &call);
    CHECK(!result.exited);
    return result.value;
}

// The one native call the last ARM call made was AArch64's `number` with `args`.
static void made(uint64_t number, uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5) {
    CHECK_EQ(native_count, 1);
    CHECK_EQ(natives[0].number, number);
    const uint64_t want[6] = {a0, a1, a2, a3, a4, a5};
    for (int i = 0; i < 6; ++i) {
        if (natives[0].args[i] == want[i]) continue;
        fprintf(stderr, "AArch64 call %llu, argument %d: 0x%llx, expected 0x%llx\n", (unsigned long long)number, i,
                (unsigned long long)natives[0].args[i], (unsigned long long)want[i]);
        ++check_failures;
    }
}

static const uint64_t FDCWD = (uint64_t)(int64_t)-100;

// ---- Numbers and arguments --------------------------------------------------------------------

static void check_paths(void) {
    // open(path, flags, mode): openat(AT_FDCWD, ...), the flags as they are (ARM's O_DIRECTORY 040000
    // is AArch64's, not x86-64's 0200000).
    CHECK_EQ(arm(5, 0x1000, 040000 | 0100, 0644, 0, 0, 0), 0);
    made(56, FDCWD, 0x1000, 040000 | 0100, 0644, 0, 0);
    CHECK_EQ(arm(8, 0x1000, 0600, 0, 0, 0, 0), 0); // creat: O_CREAT | O_WRONLY | O_TRUNC
    made(56, FDCWD, 0x1000, 01101, 0600, 0, 0);
    CHECK_EQ(arm(40, 0x1000, 0, 0, 0, 0, 0), 0); // rmdir: unlinkat(AT_FDCWD, path, AT_REMOVEDIR)
    made(35, FDCWD, 0x1000, 0x200, 0, 0, 0);
    CHECK_EQ(arm(198, 0x1000, 5, 6, 0, 0, 0), 0); // lchown32: fchownat(..., AT_SYMLINK_NOFOLLOW)
    made(54, FDCWD, 0x1000, 5, 6, 0x100, 0);
    // openat's descriptor is an int: AT_FDCWD in r0 reaches AArch64's call sign-extended.
    CHECK_EQ(arm(322, 0xffffff9c, 0x1000, 0, 0, 0, 0), 0);
    made(56, FDCWD, 0x1000, 0, 0, 0, 0);
}

// 64-bit arguments in even register pairs, low word first (EABI; arm64's arg_u64 / regs_to_64).
static void check_pairs(void) {
    // pread64(fd, buf, count, pad, pos): pos in r4/r5.
    CHECK_EQ(arm(180, 3, 0x2000, 100, 0xdead, 0x89abcdef, 0x1), 0);
    made(67, 3, 0x2000, 100, 0x189abcdefull, 0, 0);
    CHECK_EQ(arm(181, 4, 0x2000, 100, 0xdead, 0x10, 0x2), 0); // pwrite64
    made(68, 4, 0x2000, 100, 0x200000010ull, 0, 0);
    // truncate64(path, pad, length), ftruncate64(fd, pad, length): length in r2/r3.
    CHECK_EQ(arm(193, 0x1000, 0xdead, 0x1, 0x2, 0, 0), 0);
    made(45, 0x1000, 0x200000001ull, 0, 0, 0, 0);
    CHECK_EQ(arm(194, 7, 0xdead, 0x3, 0x4, 0, 0), 0);
    made(46, 7, 0x400000003ull, 0, 0, 0, 0);
    // readahead(fd, pad, offset, count): offset r2/r3, count r4.
    CHECK_EQ(arm(225, 7, 0xdead, 0x5, 0x6, 4096, 0), 0);
    made(213, 7, 0x600000005ull, 4096, 0, 0, 0);
    // fallocate(fd, mode, offset, len): r2/r3 and r4/r5.
    CHECK_EQ(arm(352, 7, 1, 0x7, 0x8, 0x9, 0xa), 0);
    made(47, 7, 1, 0x800000007ull, 0xa00000009ull, 0, 0);
    // arm_fadvise64_64(fd, advice, offset, len): ARM's order, AArch64's fadvise64(fd, offset, len, advice).
    CHECK_EQ(arm(270, 7, 4, 0x11, 0x1, 0x22, 0x2), 0);
    made(223, 7, 0x100000011ull, 0x200000022ull, 4, 0, 0);
    // sync_file_range2(fd, flags, offset, nbytes): sync_file_range(fd, offset, nbytes, flags).
    CHECK_EQ(arm(341, 7, 2, 0x33, 0x3, 0x44, 0x4), 0);
    made(84, 7, 0x300000033ull, 0x400000044ull, 2, 0, 0);
    // preadv(fd, vec, vlen, pos_l, pos_h): compat_sys_preadv's split, not a pair (r3/r4).
    CHECK_EQ(arm(361, 7, 0, 0, 0x55, 0x5, 0), 0);
    CHECK_EQ(native_count, 1);
    CHECK_EQ(natives[0].number, 69);
    CHECK_EQ(natives[0].args[3], 0x500000055ull);
    // _llseek(fd, high, low, result, whence): its own order.
    CHECK_EQ(arm(140, 7, 0x1, 0x2, at(0x100), 0, 0), 0);
    made(62, 7, 0x100000002ull, 0, 0, 0, 0);
}

// mmap2: the offset in 4096-byte units (aarch32_mmap2), the descriptor an int.
static void check_mmap2(void) {
    CHECK_EQ(arm(192, 0, 8192, 3, 0x22, 0xffffffff, 0x10), 0);
    made(222, 0, 8192, 3, 0x22, UINT64_MAX, 0x10000);
    CHECK_EQ(arm(192, 0x40000, 4096, 1, 0x2, 5, 0xfffff), 0);
    made(222, 0x40000, 4096, 1, 0x2, 5, 0xfffff000ull);
}

// ARM's struct stat64, offsets from arch/arm/include/uapi/asm/stat.h with the EABI's alignment.
static void check_stat64_layout(const unsigned char *s) {
    uint64_t u64;
    uint32_t u32;
#define AT64(off, want) do { memcpy(&u64, s + (off), 8); CHECK_EQ(u64, (uint64_t)(want)); } while (0)
#define AT32(off, want) do { memcpy(&u32, s + (off), 4); CHECK_EQ(u32, (uint32_t)(want)); } while (0)
    AT64(0, native_stat.st_dev);
    AT32(8, 0);                               // __pad0
    AT32(12, (uint32_t)native_stat.st_ino);   // __st_ino
    AT32(16, native_stat.st_mode);
    AT32(20, native_stat.st_nlink);
    AT32(24, native_stat.st_uid);
    AT32(28, native_stat.st_gid);
    AT64(32, native_stat.st_rdev);
    AT32(40, 0);                              // __pad3
    AT32(44, 0);                              // the EABI's alignment of st_size
    AT64(48, native_stat.st_size);
    AT32(56, native_stat.st_blksize);
    AT32(60, 0);
    AT64(64, native_stat.st_blocks);
    AT32(72, native_stat.st_atime_sec);
    AT32(76, native_stat.st_atime_nsec);
    AT32(80, native_stat.st_mtime_sec);
    AT32(84, native_stat.st_mtime_nsec);
    AT32(88, native_stat.st_ctime_sec);
    AT32(92, native_stat.st_ctime_nsec);
    AT64(96, native_stat.st_ino);
#undef AT64
#undef AT32
}

static void check_stat(void) {
    unsigned char *out = base + 0x1000;
    memset(out, 0xee, 112);
    // stat64(path, buf): AArch64 has no stat; newfstatat(AT_FDCWD, path, scratch, 0).
    CHECK_EQ(arm(195, 0x1000, at(0x1000), 0, 0, 0, 0), 0);
    CHECK_EQ(native_count, 1);
    CHECK_EQ(natives[0].number, 79);
    CHECK_EQ(natives[0].args[0], FDCWD);
    CHECK_EQ(natives[0].args[3], 0);
    CHECK(natives[0].args[2] < sp_value && natives[0].args[2] >= at(0)); // below the stack pointer
    check_stat64_layout(out);
    CHECK_EQ(out[104], 0xee); // 104 bytes, not one more
    // lstat64: AT_SYMLINK_NOFOLLOW. fstat64(fd, buf): fstat. fstatat64(dirfd, path, buf, flags).
    CHECK_EQ(arm(196, 0x1000, at(0x1000), 0, 0, 0, 0), 0);
    CHECK_EQ(natives[0].args[3], 0x100);
    memset(out, 0xee, 112);
    CHECK_EQ(arm(197, 9, at(0x1000), 0, 0, 0, 0), 0);
    CHECK_EQ(natives[0].number, 80);
    CHECK_EQ(natives[0].args[0], 9);
    check_stat64_layout(out);
    CHECK_EQ(arm(327, 0xffffff9c, 0x1000, at(0x1000), 0x100, 0, 0), 0);
    CHECK_EQ(natives[0].number, 79);
    CHECK_EQ(natives[0].args[0], FDCWD);
    CHECK_EQ(natives[0].args[3], 0x100);
    check_stat64_layout(out);
}

// statfs64's size: 84 (the packed struct), and 88, which arm64's aarch32_statfs64 takes as 84.
static void check_statfs64(void) {
    unsigned char *out = base + 0x2000;
    memset(out, 0xee, 96);
    CHECK_EQ(arm(267, 5, 88, at(0x2000), 0, 0, 0), 0);
    CHECK_EQ(native_count, 1);
    CHECK_EQ(natives[0].number, 44);
    uint32_t word;
    memcpy(&word, out, 4);
    CHECK_EQ(word, 0x01021994);
    uint64_t blocks;
    memcpy(&blocks, out + 8, 8); // f_blocks right after f_type and f_bsize: packed to 4
    CHECK_EQ(blocks, 0x100000000ull);
    CHECK_EQ(out[84], 0xee);
    CHECK_EQ(arm(267, 5, 84, at(0x2000), 0, 0, 0), 0);
    CHECK_EQ(arm(267, 5, 87, at(0x2000), 0, 0, 0), -LINUX_EINVAL);
    CHECK_EQ(native_count, 0);
}

// fcntl64 with F_SETLK64 and the EABI's struct flock64: 32 bytes, its long longs 8-aligned.
static void check_flock64(void) {
    unsigned char *lock = base + 0x3000;
    memset(lock, 0, 32);
    int16_t type = 1, whence = 0;
    int64_t start = 0x100000000ll, len = 0x10;
    int32_t pid = 77;
    memcpy(lock + 0, &type, 2);
    memcpy(lock + 2, &whence, 2);
    memcpy(lock + 8, &start, 8);
    memcpy(lock + 16, &len, 8);
    memcpy(lock + 24, &pid, 4);
    CHECK_EQ(arm(221, 6, 13 /* F_SETLK64 */, at(0x3000), 0, 0, 0), 0);
    CHECK_EQ(native_count, 1);
    CHECK_EQ(natives[0].number, 25);
    CHECK_EQ(natives[0].args[1], 6); // F_SETLK, the native one
    const unsigned char *copy = (const unsigned char *)(uintptr_t)natives[0].args[2];
    int64_t copied;
    memcpy(&copied, copy + 8, 8);
    CHECK_EQ(copied, start);
    memcpy(&copied, copy + 16, 8);
    CHECK_EQ(copied, len);
}

static void check_processes(void) {
    // clone(flags, stack, ptid, tls, ctid): CLONE_BACKWARDS, AArch64's order, tls a plain value.
    CHECK_EQ(arm(120, 0x7d0f00, 0x4000, 0x5000, 0xabcd0000, 0x6000, 0), 0);
    made(220, 0x7d0f00, 0x4000, 0x5000, 0xabcd0000, 0x6000, 0);
    CHECK_EQ(arm(2, 0, 0, 0, 0, 0, 0), 0); // fork: clone(SIGCHLD)
    made(220, 17, 0, 0, 0, 0, 0);
    CHECK_EQ(arm(190, 0, 0, 0, 0, 0, 0), 0); // vfork: clone(CLONE_VM | CLONE_VFORK | SIGCHLD)
    made(220, 0x4111, 0, 0, 0, 0, 0);
    // nice(5) from nice 0: setpriority(PRIO_PROCESS, 0, 5).
    getpriority_answer = 20;
    CHECK_EQ(arm(34, 5, 0, 0, 0, 0, 0), 0);
    CHECK_EQ(native_count, 2);
    CHECK_EQ(natives[1].number, 140);
    CHECK_EQ(natives[1].args[2], 5);
    // exit_group(-1): the status an int.
    CHECK_EQ(arm(248, 0xffffffff, 0, 0, 0, 0, 0), 0);
    made(94, UINT64_MAX, 0, 0, 0, 0, 0);
}

static void check_events(void) {
    // poll(fds, n, 1500 ms): ppoll with {1, 500000000}; a negative timeout is none.
    CHECK_EQ(arm(168, 0x1000, 2, 1500, 0, 0, 0), 0);
    CHECK_EQ(native_count, 1);
    CHECK_EQ(natives[0].number, 73);
    const int64_t *ts = (const int64_t *)(uintptr_t)natives[0].args[2];
    CHECK(ts != NULL);
    if (ts) {
        CHECK_EQ(ts[0], 1);
        CHECK_EQ(ts[1], 500000000);
    }
    CHECK_EQ(arm(168, 0x1000, 2, 0xffffffff, 0, 0, 0), 0);
    made(73, 0x1000, 2, 0, 0, 0, 0);
    // epoll_wait(epfd, events, max, timeout): epoll_pwait with no mask.
    CHECK_EQ(arm(252, 3, 0x1000, 8, 0xffffffff, 0, 0), 0);
    made(22, 3, 0x1000, 8, UINT64_MAX, 0, 8);
    CHECK_EQ(arm(250, 0, 0, 0, 0, 0, 0), -LINUX_EINVAL); // epoll_create(0)
    CHECK_EQ(native_count, 0);
    // dup2 of a descriptor onto itself: that descriptor, once fcntl(F_GETFD) finds it open.
    CHECK_EQ(arm(63, 4, 4, 0, 0, 0, 0), 4);
    made(25, 4, 1, 0, 0, 0, 0);
    CHECK_EQ(arm(63, 4, 5, 0, 0, 0, 0), 0);
    made(24, 4, 5, 0, 0, 0, 0);
    // The time64 calls are AArch64's own.
    CHECK_EQ(arm(403, 1, 0x1000, 0, 0, 0, 0), 0); // clock_gettime64
    made(113, 1, 0x1000, 0, 0, 0, 0);
}

static void check_sockets(void) {
    CHECK_EQ(arm(281, 2, 1, 0, 0, 0, 0), 0); // socket: no socketcall in the EABI
    made(198, 2, 1, 0, 0, 0, 0);
    CHECK_EQ(arm(289, 3, 0x1000, 10, 0x40, 0, 0), 0); // send: sendto(..., NULL, 0)
    made(206, 3, 0x1000, 10, 0x40, 0, 0);
    CHECK_EQ(arm(298, 1, 0x1000, 1, 0, 0, 0), 0); // semop: no ipc multiplexer either
    made(193, 1, 0x1000, 1, 0, 0, 0);
}

// ---- Through linux_aarch32_syscall: unknown numbers, the private calls, the lock classes -------------

static uint64_t tls_value;
static int tls_calls;
static void thread_bases(KernelTask *t, int set, uint64_t bases[2]) {
    CHECK(t == &task);
    CHECK(set);
    CHECK_EQ(bases[1], 0);
    tls_value = bases[0];
    ++tls_calls;
}
static const HostTask host_task = {.thread_bases = thread_bases};
static const Host host = {.task = &host_task};
static const Host host_without = {0};

static uint64_t synced_start, synced_size;
static int synced, invalidated;
static void invalidate(void *backend, uint64_t start, size_t size) {
    (void)backend, (void)start, (void)size;
    ++invalidated;
}
static void code_sync(void *backend, uint64_t start, size_t size) {
    (void)backend;
    synced_start = start, synced_size = size;
    ++synced;
}
static void no_block(void *backend) { (void)backend; }
static const ExecHooks hooks = {.invalidate = invalidate, .code_sync = code_sync, .host_block = no_block,
                                .host_unblock = no_block};

static int64_t syscall_arm(uint64_t number, uint64_t r0, uint64_t r1, uint64_t r2) {
    GuestSyscall call = {.number = number, .args = {r0, r1, r2}, .abi = GUEST_AARCH32, .regs = regs};
    GuestSyscallResult result = linux_aarch32_syscall(&task, &call);
    CHECK(!result.exited);
    kernel_lock_release(&task); // what the call's class took, which the caller lets go of
    CHECK_EQ(task.locks_held, 0);
    return result.value;
}

static void check_private(void) {
    // set_tls (0x0f0005): r0 to the worker's TPIDRRO_EL0.
    CHECK_EQ(syscall_arm(0x0f0005, 0xb6ff1234, 0, 0), 0);
    CHECK_EQ(tls_calls, 1);
    CHECK_EQ(tls_value, 0xb6ff1234);
    process.host = &host_without;
    CHECK_EQ(syscall_arm(0x0f0005, 1, 0, 0), -LINUX_ENOSYS);
    process.host = &host;
    // cacheflush(start, end, 0) (0x0f0002): the backend's code sync of the range.
    exec_hooks_set(&memory, &hooks, NULL);
    CHECK_EQ(syscall_arm(0x0f0002, at(0x100), at(0x300), 0), 0);
    CHECK_EQ(synced, 1);
    CHECK_EQ(synced_start, at(0x100));
    CHECK_EQ(synced_size, 0x200);
    CHECK_EQ(syscall_arm(0x0f0002, at(0x100), at(0x100), 0), 0); // empty
    CHECK_EQ(syscall_arm(0x0f0002, at(0x300), at(0x100), 0), -LINUX_EINVAL);
    CHECK_EQ(syscall_arm(0x0f0002, at(0x100), at(0x300), 1), -LINUX_EINVAL);
    CHECK_EQ(syscall_arm(0x0f0002, at(CODE - 0x100), at(CODE + 0x100), 0), -LINUX_EFAULT); // into the hole
    CHECK_EQ(syscall_arm(0x0f0002, at(NOREAD), at(NOREAD + 0x10), 0), -LINUX_EFAULT);      // unreadable
    CHECK_EQ(synced, 1);
    CHECK_EQ(invalidated, 0);
    // Without code_sync the backend's invalidate drops the range.
    static const ExecHooks plain = {.invalidate = invalidate, .host_block = no_block, .host_unblock = no_block};
    exec_hooks_set(&memory, &plain, NULL);
    CHECK_EQ(syscall_arm(0x0f0002, at(0x100), at(0x300), 0), 0);
    CHECK_EQ(invalidated, 1);
    exec_hooks_set(&memory, NULL, NULL);
    // breakpoint, usr26, usr32 and get_tls are ENOSYS on arm64, as is any other number below 0x0f0800.
    const uint64_t enosys[] = {0x0f0000, 0x0f0001, 0x0f0003, 0x0f0004, 0x0f0006, 0x0f07ff, 0x0f0800};
    for (size_t i = 0; i < sizeof(enosys) / sizeof(enosys[0]); ++i)
        CHECK_EQ(syscall_arm(enosys[i], 0, 0, 0), -LINUX_ENOSYS);
}

static void check_unknown(void) {
    // Numbers ARM does not have (OABI's old mmap 90, socketcall 102), the 16-bit uid calls left
    // out (getuid 24), one past the table, and far past it.
    const uint64_t enosys[] = {90, 102, 24, 453, 0xefff, 0x1000000};
    for (size_t i = 0; i < sizeof(enosys) / sizeof(enosys[0]); ++i) {
        CHECK_EQ(syscall_arm(enosys[i], 0, 0, 0), -LINUX_ENOSYS);
        CHECK_EQ(kernel_compat_native_number(GUEST_AARCH32, enosys[i]), UINT64_MAX);
    }
}

static void check_table(void) {
    CHECK(kernel_compat_machine(GUEST_AARCH32));
    CHECK_EQ(kernel_compat_native_machine(GUEST_AARCH32), GUEST_AARCH64);
    CHECK_EQ(strcmp(kernel_compat_syscall_name(GUEST_AARCH32, 5), "open"), 0);
    CHECK_EQ(strcmp(kernel_compat_syscall_name(GUEST_AARCH32, 270), "arm_fadvise64_64"), 0);
    CHECK_EQ(strcmp(kernel_compat_syscall_name(GUEST_AARCH32, 0x0f0005), "set_tls"), 0);
    CHECK_EQ(strcmp(kernel_compat_syscall_name(GUEST_AARCH32, 0x0f0002), "cacheflush"), 0);
    CHECK(kernel_compat_syscall_name(GUEST_AARCH32, 0x0f0006) == NULL);
    CHECK_EQ(kernel_compat_native_number(GUEST_AARCH32, 270), 223); // fadvise64
    CHECK_EQ(kernel_compat_native_number(GUEST_AARCH32, 263), 113); // clock_gettime
    // The lock class is the AArch64 call's: open is openat's, mmap2 mmap's, futex none.
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH32, 5).lock, kernel_syscall_info(GUEST_AARCH64, 56).lock);
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH32, 192).lock, KSYS_LOCK_MM_FILE);
    CHECK_EQ(kernel_syscall_info(GUEST_AARCH32, 240).lock, KSYS_LOCK_NONE);
    CHECK(kernel_syscall_info(GUEST_AARCH32, 248).flags & KSYS_ENDS_VFORK); // exit_group
    CHECK(!(kernel_syscall_info(GUEST_AARCH32, 24).flags & KSYS_LISTED));
}

int main(void) {
    if (arena_init()) return 1;
    process = (KernelProcess){.machine = GUEST_AARCH64, .abi = &arm_abi, .host = &host, .memory = &memory};
    kernel_locks_init(&process.locks);
    task = (KernelTask){.process = &process};
    kernel_task_link(&task);
    recorder = kernel_compat_aarch32;
    recorder.dispatch = record_native;

    check_paths();
    check_pairs();
    check_mmap2();
    check_stat();
    check_statfs64();
    check_flock64();
    check_processes();
    check_events();
    check_sockets();
    check_private();
    check_unknown();
    check_table();

    kernel_task_unlink(&task);
    munmap(base, ARENA);
    return check_result();
}
