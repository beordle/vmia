// A Linux x86-64 guest process on a Linux x86-64 host, run by one of the engines of
// linux/engine.h.
//
//   elfrun-linux PROGRAM [ARG...]
//
// ELFRUN_ENGINE=native|shadow|aot chooses the engine; see select_engine. ELFRUN_INSN_POLICY sets
// what the translating engines do with host-revealing instructions (x86_insn_policy_parse), for
// example ELFRUN_INSN_POLICY=cpuid=emulate,rdtsc=emulate,rdrand=forbid.
//
// The Linux host is for development and verification, not a product: there is no launcher and
// no sandbox (refactor/06-hosts.md). Its descriptors are the host's: standard streams and pipes
// are host descriptors, and system calls on them go to the host kernel with the guest's own
// pointers, which is sound because guest addresses are host addresses.
//
// Not implemented yet: a root filesystem (open fails with ENOENT), dynamic ELF, threads, fork,
// execve, and guest signal delivery (a guest fault ends the process with that signal).

#include "memory.h"
#include "engine.h"
#include "../core/abi_wire.h"
#include "../core/errno_map.h"
#include "../core/guest.h"
#include "../core/vdso.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/uio.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum {
    STACK_BYTES = 8 << 20,
    SIGNAL_COUNT = 64,
    ARCH_SET_FS = 0x1002,
    ARCH_GET_FS = 0x1003,
    EXIT_WORKER_FAILURE = 125,
};
static const uint64_t GUEST_BASE = 0x10000; // the usual vm.mmap_min_addr
// The top of guest memory when the worker lies above it, as a PIE normally does (at 0x55... and
// up, wherever ASLR puts it). A fixed top gives the guest the same layout on every run: the
// stack, the program and every mapping land at the same addresses, so translated images stay
// valid in the cache and a run can be reproduced.
static const uint64_t GUEST_TOP = UINT64_C(1) << 46;

// struct sigaction as the x86-64 kernel sees it (rt_sigaction).
typedef struct {
    uint64_t handler, flags, restorer, mask;
} GuestSigaction;

static struct {
    LinuxAddressSpace space;
    GuestFdTable files;
    pthread_mutex_t lock;
    LinuxGuestThread main_thread;
    GuestSigaction actions[SIGNAL_COUNT];
    uint32_t umask;
} worker = {.lock = PTHREAD_MUTEX_INITIALIZER, .umask = 022};

static GuestMemory *memory(void) { return &worker.space.memory; }

static _Noreturn void fail(const char *message) {
    fprintf(stderr, "elfrun-linux: %s\n", message);
    _exit(EXIT_WORKER_FAILURE);
}

// The process lock is held while a system call runs, and dropped while it blocks in the host.
static void block_begin(void) { pthread_mutex_unlock(&worker.lock); }
static void block_end(void) { pthread_mutex_lock(&worker.lock); }

static int64_t host_result(int64_t result) { return result < 0 ? -(int64_t)errno : result; }

static int writable(uint64_t address, size_t size) {
    return guest_memory_prefix(memory(), (GuestAddress){address}, size, GUEST_WRITE) == size;
}

static void close_native(GuestFdResource resource) { close((int)resource.handle); }

static GuestFdResource native_resource(int fd) {
    return (GuestFdResource){.handle = (uintptr_t)fd, .kind = GUEST_FILE_NATIVE, .close = close_native};
}

// The host descriptor behind a guest descriptor, or -1.
static int native_fd(int guest_fd) {
    const GuestFdResource *resource = guest_fd_get(&worker.files, guest_fd);
    return resource && resource->kind == GUEST_FILE_NATIVE ? (int)resource->handle : -1;
}

static int64_t stream_rw(GuestFdResource resource, GuestAddress address, size_t size, int writing) {
    if (resource.kind != GUEST_FILE_NATIVE) return -LINUX_EBADF;
    void *buffer = (void *)(uintptr_t)address.value;
    block_begin();
    ssize_t count = writing ? write((int)resource.handle, buffer, size) : read((int)resource.handle, buffer, size);
    int error = errno;
    block_end();
    return count < 0 ? -(int64_t)error : count;
}

_Static_assert(sizeof(GuestIOVec) == sizeof(struct iovec), "GuestIOVec matches struct iovec");

static int64_t stream_vectors(GuestFdResource resource, const GuestIOVec *vectors, size_t count, int writing) {
    if (resource.kind != GUEST_FILE_NATIVE) return -LINUX_EBADF;
    const struct iovec *host = (const struct iovec *)(const void *)vectors;
    block_begin();
    ssize_t total = writing ? writev((int)resource.handle, host, (int)count) : readv((int)resource.handle, host, (int)count);
    int error = errno;
    block_end();
    return total < 0 ? -(int64_t)error : total;
}

static int64_t stream_writev(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    return stream_vectors(resource, vectors, count, 1);
}

static int64_t stream_readv(GuestFdResource resource, const GuestIOVec *vectors, size_t count) {
    return stream_vectors(resource, vectors, count, 0);
}

static KernelTimespec timespec_of(struct timespec time) {
    return (KernelTimespec){time.tv_sec, time.tv_nsec};
}

static int64_t file_status(int guest_fd, uint64_t output) {
    int fd = native_fd(guest_fd);
    if (fd < 0) return guest_fd_get(&worker.files, guest_fd) ? -LINUX_EINVAL : -LINUX_EBADF;
    if (!writable(output, sizeof(LinuxStatX86_64))) return -LINUX_EFAULT;
    struct stat host;
    if (fstat(fd, &host)) return -errno;
    KernelStat status = {
        .dev = host.st_dev, .ino = host.st_ino, .nlink = host.st_nlink, .mode = host.st_mode,
        .uid = guest_effective_uid(), .gid = guest_effective_gid(), .rdev = host.st_rdev,
        .size = host.st_size, .blksize = host.st_blksize, .blocks = host.st_blocks,
        .atime = timespec_of(host.st_atim), .mtime = timespec_of(host.st_mtim), .ctime = timespec_of(host.st_ctim),
    };
    LinuxStatX86_64 wire;
    abi_encode_stat_x86_64(&status, &wire);
    memcpy((void *)(uintptr_t)output, &wire, sizeof(wire));
    return 0;
}

// The terminal requests a native descriptor answers, with the size of their argument. The host
// kernel reads and writes the guest's argument directly: both use the same layouts.
static int64_t terminal_control(const uint64_t args[6]) {
    static const struct { uint32_t request, size; int output; } requests[] = {
        {0x5401, 36, 1}, // TCGETS
        {0x5402, 36, 0}, {0x5403, 36, 0}, {0x5404, 36, 0}, // TCSETS, TCSETSW, TCSETSF
        {0x540f, 4, 1},  // TIOCGPGRP
        {0x5413, 8, 1},  // TIOCGWINSZ
        {0x5414, 8, 0},  // TIOCSWINSZ
    };
    int fd = native_fd((int)(uint32_t)args[0]);
    if (fd < 0) return guest_fd_get(&worker.files, (int)(uint32_t)args[0]) ? -LINUX_ENOTTY : -LINUX_EBADF;
    for (size_t i = 0; i < sizeof(requests) / sizeof(requests[0]); ++i) {
        if (requests[i].request != (uint32_t)args[1]) continue;
        unsigned access = requests[i].output ? GUEST_WRITE : GUEST_READ;
        if (guest_memory_prefix(memory(), (GuestAddress){args[2]}, requests[i].size, access) != requests[i].size)
            return -LINUX_EFAULT;
        return host_result(ioctl(fd, requests[i].request, (void *)(uintptr_t)args[2]));
    }
    return -LINUX_ENOTTY;
}

static int64_t file_control(const uint64_t args[6]) {
    enum { F_GETFL_ = 3, F_SETFL_ = 4 };
    int fd = native_fd((int)(uint32_t)args[0]);
    if (fd < 0) return -LINUX_EBADF;
    if (args[1] == F_GETFL_) {
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0) return -errno;
        return (flags & O_ACCMODE) | (flags & O_APPEND ? KOPEN_APPEND : 0) |
               (flags & O_NONBLOCK ? KOPEN_NONBLOCK : 0);
    }
    if (args[1] == F_SETFL_) {
        int flags = (args[2] & KOPEN_APPEND ? O_APPEND : 0) | (args[2] & KOPEN_NONBLOCK ? O_NONBLOCK : 0);
        return host_result(fcntl(fd, F_SETFL, flags));
    }
    return -LINUX_EINVAL;
}

static int64_t make_pipe(uint64_t output, uint64_t flags) {
    if (flags & ~(uint64_t)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    if (!writable(output, 2 * sizeof(int32_t))) return -LINUX_EFAULT;
    int host[2];
    if (pipe2(host, O_CLOEXEC | (flags & KOPEN_NONBLOCK ? O_NONBLOCK : 0))) return -errno;
    unsigned fd_flags = flags & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    int32_t guest[2];
    guest[0] = guest_fd_add(&worker.files, native_resource(host[0]), fd_flags);
    if (guest[0] < 0) {
        close(host[1]);
        return guest[0];
    }
    guest[1] = guest_fd_add(&worker.files, native_resource(host[1]), fd_flags);
    if (guest[1] < 0) {
        guest_fd_close(&worker.files, guest[0]);
        return guest[1];
    }
    memcpy((void *)(uintptr_t)output, guest, sizeof(guest));
    return 0;
}

static int64_t map(const uint64_t args[6]) {
    int fd = -1;
    if (!(args[3] & MAP_ANONYMOUS)) {
        fd = native_fd((int)(uint32_t)args[4]);
        if (fd < 0) return guest_fd_get(&worker.files, (int)(uint32_t)args[4]) ? -LINUX_ENODEV : -LINUX_EBADF;
    }
    return linux_memory_map(&worker.space, args, fd);
}

static int64_t arch_control(LinuxGuestThread *thread, uint64_t code, uint64_t argument) {
    switch (code) {
    case ARCH_SET_FS:
        if (argument >= worker.space.high) return -LINUX_EPERM;
        thread->guest_fs = argument; // the engine gives it to guest code on return
        return 0;
    case ARCH_GET_FS:
        if (!writable(argument, sizeof(uint64_t))) return -LINUX_EFAULT;
        memcpy((void *)(uintptr_t)argument, &thread->guest_fs, sizeof(uint64_t));
        return 0;
    default:
        // ARCH_SET_GS and the rest: the engine keeps its thread block in the GS base.
        return -LINUX_EINVAL;
    }
}

// Signal dispositions and masks are recorded so that libc sees consistent answers; nothing is
// delivered to the guest yet.
static int64_t signal_action(const uint64_t args[6]) {
    uint32_t signal = (uint32_t)args[0];
    if (args[3] != sizeof(uint64_t) || signal < 1 || signal > SIGNAL_COUNT) return -LINUX_EINVAL;
    GuestSigaction *action = &worker.actions[signal - 1];
    if (args[1] && (signal == 9 || signal == 19)) return -LINUX_EINVAL; // SIGKILL, SIGSTOP
    if (args[1] && guest_memory_prefix(memory(), (GuestAddress){args[1]}, sizeof(*action), GUEST_READ) !=
                       sizeof(*action))
        return -LINUX_EFAULT;
    if (args[2] && !writable(args[2], sizeof(*action))) return -LINUX_EFAULT;
    GuestSigaction previous = *action;
    if (args[1]) memcpy(action, (const void *)(uintptr_t)args[1], sizeof(*action));
    if (args[2]) memcpy((void *)(uintptr_t)args[2], &previous, sizeof(previous));
    return 0;
}

static int64_t signal_mask(LinuxGuestThread *thread, const uint64_t args[6]) {
    enum { BLOCK, UNBLOCK, SETMASK };
    if (args[3] != sizeof(uint64_t)) return -LINUX_EINVAL;
    uint64_t previous = thread->signal_mask, set = 0;
    if (args[1]) {
        if (args[0] > SETMASK) return -LINUX_EINVAL;
        if (guest_memory_prefix(memory(), (GuestAddress){args[1]}, sizeof(set), GUEST_READ) != sizeof(set))
            return -LINUX_EFAULT;
        memcpy(&set, (const void *)(uintptr_t)args[1], sizeof(set));
        set &= ~((UINT64_C(1) << 8) | (UINT64_C(1) << 18)); // SIGKILL, SIGSTOP
    }
    if (args[2] && !writable(args[2], sizeof(previous))) return -LINUX_EFAULT;
    if (args[1])
        thread->signal_mask = args[0] == BLOCK ? previous | set : args[0] == UNBLOCK ? previous & ~set : set;
    if (args[2]) memcpy((void *)(uintptr_t)args[2], &previous, sizeof(previous));
    return 0;
}

static int sample_clock(uint32_t clock, int resolution, int64_t value[2]) {
    struct timespec time;
    if ((resolution ? clock_getres : clock_gettime)((clockid_t)clock, &time)) return -errno;
    value[0] = time.tv_sec;
    value[1] = time.tv_nsec;
    return 0;
}

static int64_t current_directory(uint64_t output, uint64_t size) {
    static const char root[] = "/";
    if (size < sizeof(root)) return -LINUX_ERANGE;
    if (!writable(output, sizeof(root))) return -LINUX_EFAULT;
    memcpy((void *)(uintptr_t)output, root, sizeof(root));
    return sizeof(root);
}

// Calls that wait in the host kernel on guest memory: the host reads and writes the guest's
// pointers itself and reports EFAULT for a bad one, as Linux would.
static int64_t blocking_syscall(long number, const uint64_t args[6]) {
    block_begin();
    long result = syscall(number, args[0], args[1], args[2], args[3], args[4], args[5]);
    int error = errno;
    block_end();
    return result < 0 ? -(int64_t)error : result;
}

static LinuxGuestThread *calling_thread(void) { return linux_thread_current(); }

static int64_t operation(GuestOperation op, const uint64_t args[6]) {
    LinuxGuestThread *thread = calling_thread();
    switch (op) {
    case GUEST_MMAP: return map(args);
    case GUEST_MUNMAP: return linux_memory_unmap(&worker.space, args[0], args[1]);
    case GUEST_MPROTECT: return linux_memory_protect(&worker.space, args[0], args[1], args[2]);
    case GUEST_MREMAP: return linux_memory_remap(&worker.space, args);
    case GUEST_MADVISE: return linux_memory_advise(&worker.space, args[0], args[1], args[2]);
    case GUEST_BRK: return (int64_t)linux_memory_brk(&worker.space, args[0]);
    case GUEST_ARCH_PRCTL: return arch_control(thread, args[0], args[1]);
    case GUEST_SET_TID_ADDRESS:
        thread->clear_child_tid = (uint32_t *)(uintptr_t)args[0];
        return thread->tid;
    case GUEST_GETTID: return thread->tid;
    case GUEST_GETPID: return getpid();
    case GUEST_GETPPID: return getppid();
    case GUEST_FSTAT: return file_status((int)(uint32_t)args[0], args[1]);
    case GUEST_STATAT:
        if (args[3] & KERNEL_AT_EMPTY_PATH) {
            char empty;
            if (guest_copy_string(memory(), args[1], &empty, 1) == 0) return file_status((int)(uint32_t)args[0], args[2]);
        }
        return -LINUX_ENOENT;
    case GUEST_OPENAT: case GUEST_ACCESSAT: case GUEST_READLINKAT: case GUEST_STATX:
        return -LINUX_ENOENT; // no root filesystem yet
    case GUEST_IOCTL: return terminal_control(args);
    case GUEST_FCNTL: return file_control(args);
    case GUEST_LSEEK: {
        int fd = native_fd((int)(uint32_t)args[0]);
        return fd < 0 ? -LINUX_EBADF : host_result(lseek(fd, (off_t)args[1], (int)args[2]));
    }
    case GUEST_PIPE: return make_pipe(args[0], args[1]);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY: case GUEST_TIME:
        return linux_clock_operation(memory(), op, args, sample_clock);
    case GUEST_NANOSLEEP: return blocking_syscall(SYS_nanosleep, args);
    case GUEST_CLOCK_NANOSLEEP: return blocking_syscall(SYS_clock_nanosleep, args);
    case GUEST_FUTEX: return blocking_syscall(SYS_futex, args);
    case GUEST_GETRANDOM: return blocking_syscall(SYS_getrandom, args);
    case GUEST_YIELD: return host_result(sched_yield());
    case GUEST_SIGACTION: return signal_action(args);
    case GUEST_SIGMASK: return signal_mask(thread, args);
    case GUEST_GETCWD: return current_directory(args[0], args[1]);
    case GUEST_UMASK: {
        uint32_t previous = worker.umask;
        worker.umask = (uint32_t)args[0] & 0777;
        return previous;
    }
    default:
        return -LINUX_ENOSYS;
    }
}

static const GuestHost host = {
    .files = &worker.files,
    .rw = stream_rw,
    .writev = stream_writev,
    .readv = stream_readv,
    .operation = operation,
};

static int64_t handle_syscall(LinuxGuestThread *thread, const GuestSyscall *call) {
    (void)thread;
    pthread_mutex_lock(&worker.lock);
    GuestSyscallResult result = linux_x86_64_syscall(memory(), &host, call);
    pthread_mutex_unlock(&worker.lock);
    // There is one guest thread, so a thread exit is the process exit.
    if (result.exited) _exit((int)result.value);
    return result.value;
}

static unsigned char *read_file(const char *path, size_t *size) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return NULL;
    struct stat status;
    unsigned char *data = NULL;
    if (!fstat(fd, &status) && status.st_size > 0 && (data = malloc((size_t)status.st_size))) {
        size_t done = 0;
        while (done < (size_t)status.st_size) {
            ssize_t count = read(fd, data + done, (size_t)status.st_size - done);
            if (count <= 0) break;
            done += (size_t)count;
        }
        if (done == (size_t)status.st_size) *size = done;
        else {
            free(data);
            data = NULL;
        }
    }
    close(fd);
    return data;
}

// Maps an ELF image planned by elf_plan: one reservation for its whole span, segments copied in,
// the gaps between them unmapped, then each segment given its permissions. A position-independent
// image goes at `preferred` when that is free. Returns the load bias, or a negative Linux errno.
static int64_t load_elf(const unsigned char *data, ElfImage *image, uint64_t preferred) {
    uint64_t mask = memory()->page_size - 1;
    uint64_t low = image->regions[0].start.value & ~mask, high = low;
    for (size_t i = 0; i < image->region_count; ++i) {
        uint64_t start = image->regions[i].start.value & ~mask, end = image->regions[i].start.value + image->regions[i].size;
        if (start < high || end > UINT64_MAX - mask) return -LINUX_ENOEXEC;
        high = (end + mask) & ~mask;
    }
    int64_t base = linux_memory_reserve(&worker.space, image->fixed ? low : preferred, high - low, image->fixed);
    if (base < 0) return base;
    uint64_t bias = (uint64_t)base - low, previous_end = (uint64_t)base;
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        memcpy((void *)(uintptr_t)(region.start.value + bias), data + image->file_segments[i].offset,
               (size_t)image->file_segments[i].size);
        uint64_t start = (region.start.value & ~mask) + bias;
        uint64_t end = ((region.start.value + region.size + mask) & ~mask) + bias;
        if (start > previous_end && linux_memory_unmap(&worker.space, previous_end, start - previous_end))
            return -LINUX_ENOMEM;
        previous_end = end;
    }
    for (size_t i = 0; i < image->region_count; ++i) {
        GuestRegion region = image->regions[i];
        uint64_t start = (region.start.value & ~mask) + bias;
        uint64_t end = ((region.start.value + region.size + mask) & ~mask) + bias;
        unsigned permissions = region.permissions;
        int error = linux_memory_protect(&worker.space, start, end - start,
                                         (permissions & GUEST_READ ? PROT_READ : 0) |
                                         (permissions & GUEST_WRITE ? PROT_WRITE : 0) |
                                         (permissions & GUEST_EXEC ? PROT_EXEC : 0));
        if (error) return error;
    }
    image->entry.value += bias;
    image->phdr.value += bias;
    return (int64_t)bias;
}

// The first address after the loaded image: where its heap starts.
static uint64_t program_end(const ElfImage *image, uint64_t bias) {
    GuestRegion last = image->regions[image->region_count - 1];
    uint64_t mask = memory()->page_size - 1;
    return (last.start.value + last.size + bias + mask) & ~mask;
}

static GuestAddress install_vdso(void) {
    size_t page = memory()->page_size;
    int64_t address = linux_memory_reserve(&worker.space, 0, page, 0);
    if (address < 0 || guest_vdso_build((void *)(uintptr_t)address, page, GUEST_X86_64, GUEST_VDSO_X86_SYSCALL) ||
        linux_memory_protect(&worker.space, (uint64_t)address, page, PROT_READ | PROT_EXEC))
        fail("cannot map the Linux vDSO");
    return (GuestAddress){(uint64_t)address};
}

static void install_standard_streams(void) {
    guest_fd_table_init(&worker.files);
    for (int fd = 0; fd < 3; ++fd) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (copy < 0) continue; // a closed standard stream stays closed in the guest
        if (guest_fd_install(&worker.files, fd, native_resource(copy), 0) < 0)
            fail("cannot install the standard streams");
    }
}

// The lowest address any mapping of this process starts at. The worker (a PIE), its heap,
// libraries and stacks all lie above it, and the kernel places later host mappings top-down
// below the stack, far above it. Guest memory goes below it.
static uint64_t lowest_mapping(void) {
    int fd = open("/proc/self/maps", O_RDONLY | O_CLOEXEC);
    if (fd < 0) return 0;
    char buffer[4096];
    ssize_t size = read(fd, buffer, sizeof(buffer) - 1);
    close(fd);
    if (size <= 0) return 0;
    buffer[size] = 0;
    // The file lists mappings in address order: the first line has the lowest start.
    return strtoull(buffer, NULL, 16);
}

// Which engine runs the process:
//
//   ELFRUN_ENGINE   host                                   engine
//   native          any                                    native, or an error if unsupported
//   shadow          any                                    shadow
//   aot             any                                    aot
//   unset           FSGSBASE and Syscall User Dispatch,    native
//                   and no instruction policy
//   unset           otherwise                              shadow
//
// The choice is made before the guest starts; init has already installed the engine's signal
// handlers when it succeeds. Attach can still find Syscall User Dispatch missing, so it is part of
// the probe for the default.
static const LinuxEngine *select_engine(const LinuxEngineConfig *config, LinuxGuestThread *thread) {
    const char *wanted = getenv("ELFRUN_ENGINE");
    const LinuxEngine *engines[] = {&linux_native_engine, &linux_shadow_engine, &linux_aot_engine};
    for (size_t i = 0; i < sizeof(engines) / sizeof(engines[0]); ++i) {
        const LinuxEngine *engine = engines[i];
        if (wanted && *wanted && strcmp(wanted, engine->name)) continue;
        const char *error = engine->init(config);
        int attach = error ? 0 : engine->attach(thread);
        if (attach == -LINUX_ENOSYS) error = "the kernel does not support syscall user dispatch (Linux 5.11 or later)";
        else if (attach) error = "cannot start the guest thread";
        if (!error) return engine;
        if (wanted && *wanted) fail(error);
    }
    if (wanted && *wanted) fail("ELFRUN_ENGINE must be native, shadow or aot");
    fail("no engine can run on this host");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: elfrun-linux PROGRAM [ARG...]\n");
        return 2;
    }
    linux_trace_set_mask(linux_trace_parse_env(getenv("ELFRUN_TRACE")));
    uint64_t guest_limit = lowest_mapping() & ~((UINT64_C(1) << 30) - 1);
    if (guest_limit < (UINT64_C(1) << 32)) fail("the worker must be a position-independent executable loaded high");
    if (guest_limit > GUEST_TOP) guest_limit = GUEST_TOP;
    linux_memory_init(&worker.space, GUEST_BASE, guest_limit);
    if ((size_t)sysconf(_SC_PAGESIZE) != memory()->page_size) fail("the host page size is not 4 KiB");

    size_t size = 0;
    unsigned char *data = read_file(argv[1], &size);
    if (!data) fail("cannot read the guest program");
    LinuxEngineConfig config = {
        .handler = handle_syscall,
        .memory = memory(),
        .guest_low = worker.space.low,
        .guest_high = worker.space.high,
    };
    const char *error = x86_insn_policy_parse(getenv("ELFRUN_INSN_POLICY"), &config.insn_policy);
    if (error) fail(error);
    ElfImage image = {0};
    error = elf_plan_executable(data, size, GUEST_X86_64, &image);
    if (error) fail(error);
    if (image.interpreter) fail("dynamically linked programs need a root filesystem, which is not implemented yet");
    // The layout Linux uses: the stack at the top, a position-independent program two thirds of
    // the way up with the heap (brk) growing above it, other mappings top-down below the stack.
    int64_t stack = linux_memory_map_stack(&worker.space, STACK_BYTES);
    if (stack < 0) fail("cannot map the guest stack");
    uint64_t window = worker.space.high - worker.space.low;
    uint64_t program_base = (worker.space.low + window / 3 * 2) & ~(memory()->page_size - 1);
    int64_t bias = load_elf(data, &image, program_base);
    if (bias < 0) fail("cannot map the guest program");
    // The program's code and its entry points, for engines that translate ahead of time.
    size_t function_count = 0;
    uint64_t *entries = elf_function_addresses(data, size, (uint64_t)bias, &function_count);
    uint64_t *grown = realloc(entries, (function_count + 1) * sizeof(*entries));
    if (!grown) fail("out of memory");
    grown[function_count] = image.entry.value;
    const GuestCodeImage program = {
        .start = (image.regions[0].start.value + (uint64_t)bias) & ~(memory()->page_size - 1),
        .end = program_end(&image, (uint64_t)bias),
        .entries = grown,
        .entry_count = function_count + 1,
    };
    config.images = &program;
    config.image_count = 1;
    free(data);
    worker.space.brk_start = worker.space.brk = program_end(&image, (uint64_t)bias);
    GuestAddress vdso = install_vdso();
    unsigned char random[16];
    if (getrandom(random, sizeof(random), 0) != sizeof(random)) fail("cannot generate AT_RANDOM bytes");
    size_t envc = 0;
    while (environ[envc]) ++envc;
    GuestAddress sp;
    if (guest_initial_stack(&image, memory()->stack, (unsigned char *)(uintptr_t)stack, memory()->page_size,
                            (GuestAddress){0}, vdso, getauxval(AT_HWCAP), random, argv[1],
                            (size_t)argc - 1, argv + 1, envc, environ, &sp))
        fail("guest arguments exceed the stack");
    install_standard_streams();

    LinuxGuestThread *thread = &worker.main_thread;
    thread->tid = (uint32_t)gettid();
    const LinuxEngine *engine = select_engine(&config, thread);
    engine->enter(thread, image.entry.value, sp.value);
    abort(); // enter does not return
}
