// A Linux x86-64 guest process on a Linux x86-64 host, run by one of the engines of
// linux/engine.h.
//
//   elfrun-linux PROGRAM [ARG...]
//
// ELFRUN_ENGINE=shadow|aot chooses the engine; see select_engine. ELFRUN_INSN_POLICY sets
// what the engines do with host-revealing instructions (x86_insn_policy_parse), for
// example ELFRUN_INSN_POLICY=cpuid=emulate,rdtsc=emulate,rdrand=forbid.
//
// ELFRUN_ROOT is the host directory that is the guest's root file system, the host's own root
// when unset. The guest cannot leave it (host/posix/dir_fs.h). /proc, /sys and /dev are the
// kernel's (core/fs/kernfs.h); /dev falls back to the host's devices, such as terminals, and
// /etc to default resolv.conf and hosts. With the host's root, the guest starts in the worker's
// working directory, otherwise at "/". A dynamically linked program starts in its interpreter
// (PT_INTERP), loaded from the guest's root.
//
// The Linux host is for development and verification, not a product: there is no launcher and
// no sandbox beyond the root directory (refactor/06-hosts.md). Open files are host files
// (host/posix/host_file.h); core/ answers every file system call (core/sys_file.h).
//
// Not implemented yet: threads, fork, execve, and guest signal delivery (a guest fault ends the
// process with that signal).

#include "memory.h"
#include "engine.h"
#include "../core/abi_wire.h"
#include "../core/errno_map.h"
#include "../core/guest.h"
#include "../core/sys_file.h"
#include "../core/vdso.h"
#include "../core/vfs.h"
#include "../host/posix/dir_fs.h"
#include "../host/posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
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
    KernelFiles kernel_files;
    KernelVfs vfs;
    DirFs root;    // the guest's root file system
    DirFs devices; // the host's /dev, below the kernel's devices
    KernelMount host_devices;
    pthread_mutex_t lock;
    LinuxGuestThread main_thread;
    GuestSigaction actions[SIGNAL_COUNT];
} worker = {.lock = PTHREAD_MUTEX_INITIALIZER};

static GuestMemory *memory(void) { return &worker.space.memory; }

static _Noreturn void fail(const char *message) {
    fprintf(stderr, "elfrun-linux: %s\n", message);
    _exit(EXIT_WORKER_FAILURE);
}

// The process lock is held while a system call runs, and dropped while it blocks in the host.
static void block_begin(void) { pthread_mutex_unlock(&worker.lock); }
static void block_end(void) { pthread_mutex_lock(&worker.lock); }
static void unlock_process(void *context) { (void)context, block_begin(); }
static void lock_process(void *context) { (void)context, block_end(); }
static const KernelBlockHooks block_hooks = {.unlock_before_sleep = unlock_process, .lock_after_sleep = lock_process};

static int64_t host_result(int64_t result) { return result < 0 ? -(int64_t)errno : result; }

static int writable(uint64_t address, size_t size) {
    return guest_memory_prefix(memory(), (GuestAddress){address}, size, GUEST_WRITE) == size;
}

static int64_t make_pipe(uint64_t output, uint64_t flags) {
    if (flags & ~(uint64_t)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    if (!writable(output, 2 * sizeof(int32_t))) return -LINUX_EFAULT;
    int host[2];
    if (pipe2(host, O_CLOEXEC | (flags & KOPEN_NONBLOCK ? O_NONBLOCK : 0))) return -errno;
    unsigned fd_flags = flags & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    GuestFdResource ends[2];
    int error = host_file_open(host[0], NULL, &block_hooks, &ends[0]);
    if (error) {
        close(host[1]);
        return error;
    }
    if ((error = host_file_open(host[1], NULL, &block_hooks, &ends[1]))) {
        guest_resource_close(ends[0]);
        return error;
    }
    int32_t guest[2];
    guest[0] = guest_fd_add(&worker.files, ends[0], fd_flags);
    if (guest[0] < 0) {
        guest_resource_close(ends[1]);
        return guest[0];
    }
    guest[1] = guest_fd_add(&worker.files, ends[1], fd_flags);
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
        const GuestFdResource *file = guest_fd_get(&worker.files, (int)(uint32_t)args[4]);
        if (!file) return -LINUX_EBADF;
        if ((fd = host_file_fd(file)) < 0) return -LINUX_ENODEV;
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
    default:
        return -LINUX_ENOSYS;
    }
}

static const GuestHost host = {
    .files = &worker.files,
    .kernel_files = &worker.kernel_files,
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
    for (int fd = 0; fd < 3; ++fd) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 3);
        if (copy < 0) continue; // a closed standard stream stays closed in the guest
        GuestFdResource stream;
        if (host_file_open(copy, NULL, &block_hooks, &stream) || guest_fd_install(&worker.files, fd, stream, 0) < 0)
            fail("cannot install the standard streams");
    }
}

static int random_bytes(void *buffer, size_t length) {
    for (size_t done = 0; done < length;) {
        ssize_t count = getrandom((unsigned char *)buffer + done, length - done, 0);
        if (count < 0 && errno != EINTR) return -LINUX_EIO;
        if (count > 0) done += (size_t)count;
    }
    return 0;
}

static int64_t process_id(void) { return getpid(); }
static int64_t parent_process_id(void) { return getppid(); }

// The guest path of an open host file, for /proc/self/fd.
static int describe_host_file(GuestFdResource resource, char *out, size_t cap) {
    if (!dir_fs_describe_file(&worker.root, &resource, out, cap)) return 0;
    char inside[KERNEL_PATH_MAX];
    if (dir_fs_describe_file(&worker.devices, &resource, inside, sizeof(inside))) return -LINUX_ENOENT;
    int length = snprintf(out, cap, "%s%s", worker.host_devices.prefix, strcmp(inside, "/") ? inside : "");
    return length < 0 || (size_t)length >= cap ? -LINUX_ENAMETOOLONG : 0;
}

// The guest's mount table: its root directory, the kernel's file systems, and the lower layers
// below / and /dev.
static void mount_file_systems(void) {
    KernelFiles *files = &worker.kernel_files;
    kernel_files_init(files, &worker.files, GUEST_X86_64, &block_hooks);
    const char *root = getenv("ELFRUN_ROOT");
    if (!root || !*root) root = "/";
    if (dir_fs_init(&worker.root, root, &block_hooks) ||
        !kernel_files_mount(files, "/", &dir_fs_ops, &worker.root, dir_fs_root(&worker.root), 0))
        fail("cannot open the root directory (ELFRUN_ROOT)");
    kernel_vfs_init(&worker.vfs, GUEST_X86_64, KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV | KERNEL_VFS_MOUNT_SYS,
                    memory(), &worker.files, random_bytes, process_id, parent_process_id);
    worker.vfs.proc.describe_host_fd = describe_host_file;
    if (kernel_vfs_mount(&worker.vfs, files)) fail("cannot mount the kernel's file systems");
    if (dir_fs_init(&worker.devices, "/dev", &block_hooks)) fail("cannot open the host's /dev");
    worker.host_devices = (KernelMount){
        .prefix = "/dev", .ops = &dir_fs_ops, .fs = &worker.devices, .root = dir_fs_root(&worker.devices)};
    for (unsigned i = 0; i < files->mount_count; ++i) {
        KernelMount *mount = &files->mounts[i];
        if (!strcmp(mount->prefix, "/")) mount->fallback = &worker.vfs.etc;
        else if (!strcmp(mount->prefix, worker.host_devices.prefix)) mount->fallback = &worker.host_devices;
    }
    // core/ applies the guest's umask to what the guest creates.
    umask(0);
    char directory[KERNEL_PATH_MAX];
    if (!worker.root.confined && getcwd(directory, sizeof(directory))) kernel_files_chdir(files, directory);
}

static void load_file(const char *path, unsigned char **data, size_t *size) {
    int error = kernel_files_load(&worker.kernel_files, path, data, size);
    if (error) {
        fprintf(stderr, "elfrun-linux: cannot read %s: %s\n", path, strerror(-error));
        _exit(EXIT_WORKER_FAILURE);
    }
}

// An image loaded with `bias`, as the engines see it: its code and its entry points, for engines
// that translate ahead of time.
static GuestCodeImage code_image(const unsigned char *data, size_t size, const ElfImage *image, uint64_t bias) {
    size_t count = 0;
    uint64_t *entries = elf_function_addresses(data, size, bias, &count);
    uint64_t *grown = realloc(entries, (count + 1) * sizeof(*entries));
    if (!grown) fail("out of memory");
    grown[count] = image->entry.value;
    return (GuestCodeImage){
        .start = (image->regions[0].start.value + bias) & ~(memory()->page_size - 1),
        .end = program_end(image, bias),
        .entries = grown,
        .entry_count = count + 1,
    };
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

// Which engine runs the process: the one ELFRUN_ENGINE names (shadow or aot), aot when it is
// unset. The choice is made before the guest starts.
static const LinuxEngine *select_engine(const LinuxEngineConfig *config, LinuxGuestThread *thread) {
    const char *wanted = getenv("ELFRUN_ENGINE");
    if (!wanted || !*wanted) wanted = linux_aot_engine.name;
    const LinuxEngine *engines[] = {&linux_shadow_engine, &linux_aot_engine};
    for (size_t i = 0; i < sizeof(engines) / sizeof(engines[0]); ++i) {
        const LinuxEngine *engine = engines[i];
        if (strcmp(wanted, engine->name)) continue;
        const char *error = engine->init(config);
        if (error) fail(error);
        if (engine->attach(thread)) fail("cannot start the guest thread");
        return engine;
    }
    fail("ELFRUN_ENGINE must be shadow or aot");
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

    // Setting up the process takes the process lock, as system calls do: opening files can drop it.
    pthread_mutex_lock(&worker.lock);
    guest_fd_table_init(&worker.files);
    mount_file_systems();
    install_standard_streams();
    char program_path[KERNEL_PATH_MAX];
    if (kernel_path_normalize(worker.kernel_files.cwd.path, argv[1], program_path, sizeof(program_path), NULL))
        fail("the program path is too long");
    kernel_vfs_set_process_info(&worker.vfs, program_path, (size_t)argc - 1, argv + 1);

    size_t size = 0;
    unsigned char *data = NULL;
    load_file(argv[1], &data, &size);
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
    // The layout Linux uses: the stack at the top, a position-independent program two thirds of
    // the way up with the heap (brk) growing above it, other mappings, the interpreter among them,
    // top-down below the stack.
    int64_t stack = linux_memory_map_stack(&worker.space, STACK_BYTES);
    if (stack < 0) fail("cannot map the guest stack");
    uint64_t window = worker.space.high - worker.space.low;
    uint64_t program_base = (worker.space.low + window / 3 * 2) & ~(memory()->page_size - 1);
    int64_t bias = load_elf(data, &image, program_base);
    if (bias < 0) fail("cannot map the guest program");
    GuestCodeImage images[2] = {code_image(data, size, &image, (uint64_t)bias)};
    config.image_count = 1;
    free(data);
    worker.space.brk_start = worker.space.brk = program_end(&image, (uint64_t)bias);

    // A dynamically linked program starts in its interpreter, which loads the rest.
    uint64_t entry = image.entry.value;
    GuestAddress interpreter_base = {0};
    if (image.interpreter) {
        load_file(image.interpreter, &data, &size);
        ElfImage interpreter = {0};
        if ((error = elf_plan_library(data, size, GUEST_X86_64, &interpreter))) fail(error);
        int64_t interpreter_bias = load_elf(data, &interpreter, 0);
        if (interpreter_bias < 0) fail("cannot map the program's interpreter");
        images[config.image_count] = code_image(data, size, &interpreter, (uint64_t)interpreter_bias);
        interpreter_base.value = images[config.image_count++].start;
        entry = interpreter.entry.value;
        free(data);
        elf_plan_destroy(&interpreter);
    }
    config.images = images;

    GuestAddress vdso = install_vdso();
    unsigned char random[16];
    if (getrandom(random, sizeof(random), 0) != sizeof(random)) fail("cannot generate AT_RANDOM bytes");
    size_t envc = 0;
    while (environ[envc]) ++envc;
    GuestAddress sp;
    if (guest_initial_stack(&image, memory()->stack, (unsigned char *)(uintptr_t)stack, memory()->page_size,
                            interpreter_base, vdso, getauxval(AT_HWCAP), random, argv[1],
                            (size_t)argc - 1, argv + 1, envc, environ, &sp))
        fail("guest arguments exceed the stack");
    pthread_mutex_unlock(&worker.lock);

    LinuxGuestThread *thread = &worker.main_thread;
    thread->tid = (uint32_t)gettid();
    const LinuxEngine *engine = select_engine(&config, thread);
    engine->enter(thread, entry, sp.value);
    abort(); // enter does not return
}
