#define _GNU_SOURCE
#include "runtime.h"
#include "checkpoint.h"
#include "checkpoint_abi.h"
#include "filesystem.h"
#include "memory.h"
#include "network.h"
#include "session.h"
#include "thread_abi.h"
#include "../core/file_io.h"
#include "../core/mm.h"
#include "../core/timezone.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/futex.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/random.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#if defined(__aarch64__)
static const GuestMachine machine = GUEST_AARCH64;
#elif defined(__x86_64__)
#include <asm/prctl.h>
static const GuestMachine machine = GUEST_X86_64;
#else
#error Unsupported Linux host architecture
#endif

#define STACK_SIZE (UINT64_C(2) << 20)
#define EXEC_TEXT_LIMIT (128 * 1024)
enum { EXEC_VECTOR_LIMIT = 4096 };

static LinuxMemory memory;
static uintptr_t arena;
static pthread_mutex_t process_lock = PTHREAD_MUTEX_INITIALIZER;
static uint64_t caught_signals;
static uint64_t nondefault_signals;
static const LinuxLaunch *launch_mode;
static LinuxCheckpointState restored;
static GuestFileDescription *initial_stdio[3];
static int initial_stdio_flags[3];
static uint64_t initial_vfs_ino;

typedef struct {
    uint64_t handler, flags, restorer, mask;
} LinuxSignalAction;

typedef struct LinuxThread LinuxThread;
struct LinuxThread {
    uintptr_t host_tls, guest_tls;
    ucontext_t *interrupted;
    const ucontext_t *clone_frame;
    uint64_t clone_stack, clone_tls;
    uint64_t signal_mask, clear_tid;
    uint32_t guest_tid;
    unsigned session_slot;
    LinuxThread *active_next;
    LinuxSessionThread saved;
    LinuxSessionThread *restore_record;
    pthread_t worker;
    LinuxThread *retired_next;
    _Atomic int ready, release;
    volatile sig_atomic_t resume_pending;
    int resume_error;
    uint64_t pager_fault_pc, pager_fault_address;
};

_Static_assert(offsetof(LinuxThread, host_tls) == VMIA_LINUX_HOST_TLS, "host TLS offset");
_Static_assert(offsetof(LinuxThread, guest_tls) == VMIA_LINUX_GUEST_TLS, "guest TLS offset");
_Static_assert(sizeof(LinuxThread) <= 4096, "thread context fits in its own page");

static _Thread_local LinuxThread *thread;
static LinuxThread *retired_threads;
static LinuxThread *active_threads;
static unsigned live_threads = 1;

static void unlock_for_wait(void *context) {
    pthread_mutex_unlock(context);
}

static void lock_after_wait(void *context) {
    pthread_mutex_lock(context);
}

const KernelBlockHooks vmia_linux_block_hooks = {
    .unlock_before_sleep = unlock_for_wait, .lock_after_sleep = lock_after_wait, .ctx = &process_lock,
};

void vmia_linux_signal_entry(int signal, siginfo_t *info, void *context);
_Noreturn void vmia_linux_enter(uint64_t entry, uint64_t sp);
static int request_resume(void);
static void abort_session(int error);
static void stop_session(ucontext_t *frame);

enum { SESSION_FREEZE_SIGNAL = SIGUSR2, SESSION_WAIT_POLL_MS = 20 };

static int source_session(void) {
    return linux_session && !launch_mode->restore_input;
}

static LinuxSessionWaitSlot *session_slot(void) {
    return &linux_session->slots[linux_session_worker][thread->session_slot];
}

static void stop_if_freezing(void) {
    if (!source_session()) return;
    pthread_mutex_lock(&linux_session->gate);
    int freezing = linux_session->core.phase == SESSION_FREEZING;
    pthread_mutex_unlock(&linux_session->gate);
    if (freezing) stop_session(thread->interrupted);
}

static int64_t native_result(int64_t result) {
    return result == -1 ? -errno : result;
}

static int valid_memory(uint64_t address, size_t size, unsigned perms) {
    return guest_memory_access_prefix(&memory.guest, (GuestAddress){address}, size, perms) == size;
}

static int random_bytes(void *buf, size_t length) {
    unsigned char *next = buf;
    while (length) {
        ssize_t count = getrandom(next, length, 0);
        if (count < 0 && errno == EINTR) continue;
        if (count <= 0) return -1;
        next += count;
        length -= (size_t)count;
    }
    return 0;
}

static int64_t pid(void) {
    return linux_session && launch_mode->restore_input ? linux_session->header.worker[linux_session_worker].pid :
                                                       (uint32_t)getpid();
}

static int64_t ppid(void) {
    return linux_session ? linux_session->header.worker[linux_session_worker].parent : (uint32_t)getppid();
}

static int clock_sample(uint32_t clock, int resolution, int64_t value[2]) {
    struct timespec time;
    int result = resolution ? clock_getres((clockid_t)clock, &time) : clock_gettime((clockid_t)clock, &time);
    if (result) return -errno;
    value[0] = time.tv_sec;
    value[1] = time.tv_nsec;
    return 0;
}

static uint64_t internal_pipe_id(GuestFdResource resource) {
    if (!linux_session || linux_native_fd(&resource) < 0 || resource.metadata) return 0;
    const GuestFdTable *files = &vmia_linux_files.table;
    for (int slot = 0; slot < GUEST_FD_LIMIT; ++slot) {
        const GuestFileDescription *file = guest_fd_file(files, slot);
        if (file && linux_native_fd(guest_file_resource(file)) == (int)resource.handle)
            return linux_session_pipe_reader(file) >= 0 ? guest_file_id(file) : 0;
    }
    return 0;
}

static int64_t session_pipe_read(int fd, void *buf, size_t count, int serializable,
                                 const KernelBlockHooks *hooks) {
    if (!count) return 0;
    struct pollfd pollfd = {.fd = fd, .events = POLLIN};
    for (;;) {
        if (serializable) stop_if_freezing();
        pthread_mutex_lock(&linux_session->gate);
        // Serialize the readiness probe and consumption with other session readers.
        int ready = poll(&pollfd, 1, 0);
        int64_t result = ready < 0 ? -errno : ready ? native_result(read(fd, buf, count)) : -EAGAIN;
        int flags = ready ? 0 : fcntl(fd, F_GETFL);
        if (!ready && flags < 0) result = -errno;
        if (!ready && !serializable && linux_session->core.phase == SESSION_FREEZING) {
            fprintf(stderr, "vmia: freeze guest %ld: blocked pipe readv on host fd %d\n", (long)getpid(), fd);
            session_checkpoint_abort(&linux_session->core, -ENOTSUP);
            pthread_cond_broadcast(&linux_session->changed);
        }
        pthread_mutex_unlock(&linux_session->gate);
        if (ready || flags < 0 || (flags & O_NONBLOCK)) return result;
        hooks->unlock_before_sleep(hooks->ctx);
        (void)poll(&pollfd, 1, SESSION_WAIT_POLL_MS);
        hooks->lock_after_sleep(hooks->ctx);
    }
}

static int64_t stream_transfer(const void *context, GuestFdResource file,
                               void *buf, size_t count, int writing) {
    (void)context;
    if (!writing && internal_pipe_id(file))
        return session_pipe_read(linux_native_fd(&file), buf, count, 0, &vmia_linux_block_hooks);
    if (file.ops) return linux_file_rw(file, (GuestAddress){(uintptr_t)buf}, count, writing);
    pthread_mutex_unlock(&process_lock);
    int64_t result = linux_file_rw(file, (GuestAddress){(uintptr_t)buf}, count, writing);
    pthread_mutex_lock(&process_lock);
    return result;
}

static int64_t file_rw(GuestFdResource file, GuestAddress address, size_t count, int writing) {
    // The shared syscall layer pins the open description. Native I/O uses
    // kernel copies while other guest threads continue.
    if (guest_socket_resource(file)) return guest_socket_rw(linux_guest_sockets(), file, address, count, writing);
    uint64_t id = writing || !count ? 0 : internal_pipe_id(file);
    if (!id) return stream_transfer(NULL, file, (void *)(uintptr_t)address.value, count, writing);
    LinuxSessionWait *wait = &session_slot()->record;
    pthread_mutex_lock(&linux_session->gate);
    *wait = (LinuxSessionWait){.kind = SESSION_WAIT_PIPE_READ, .description = id,
                               .address = address.value, .length = count};
    pthread_mutex_unlock(&linux_session->gate);
    int64_t result = session_pipe_read(linux_native_fd(&file), (void *)(uintptr_t)address.value,
                                       count, 1, &vmia_linux_block_hooks);
    pthread_mutex_lock(&linux_session->gate);
    *wait = (LinuxSessionWait){0};
    pthread_mutex_unlock(&linux_session->gate);
    return result;
}

static int64_t write_vectors(GuestFdResource file, const GuestIOVec *vectors, size_t count) {
    if (guest_socket_resource(file)) return guest_socket_writev(linux_guest_sockets(), file, vectors, count);
    return guest_stream_writev(&memory.guest, file, vectors, count, stream_transfer, NULL);
}

static int64_t read_vectors(GuestFdResource file, const GuestIOVec *vectors, size_t count) {
    if (guest_socket_resource(file)) return guest_socket_readv(linux_guest_sockets(), file, vectors, count);
    return guest_stream_readv(&memory.guest, file, vectors, count, stream_transfer, NULL);
}

static int load_image(const char *path, LinuxMemory *candidate, ElfImage *elf, GuestAddress *bias,
                      char *line, size_t *line_length) {
    LinuxFiles *fs = &vmia_linux_files;
    LinuxPath file;
    int error = linux_state_resolve(&fs->state, fs->tar, path, 0, &file);
    if (error) return error;
    if (!file.mode) return -ENOENT;
    if (!S_ISREG(file.mode) || !(file.mode & 0111)) return -EACCES;
    const unsigned char *data;
    size_t size;
    if (file.upper) {
        int fd = linux_state_open(&fs->state, file.path, O_RDONLY | O_NOFOLLOW, 0);
        if (fd < 0) return fd;
        struct stat st;
        error = fstat(fd, &st) ? -errno : 0;
        if (!error && (!S_ISREG(st.st_mode) || st.st_size <= 0)) error = -ENOEXEC;
        size = error ? 0 : (size_t)st.st_size;
        data = error ? MAP_FAILED : mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
        if (!error && data == MAP_FAILED) error = -errno;
        close(fd);
        if (error) return error;
    } else {
        data = file.lower->data;
        size = file.lower->size;
    }
    if (elf_plan(data, size, machine, elf)) {
        error = -ENOEXEC;
        if (line) {
            *line_length = size < GUEST_SCRIPT_HEADER ? size : GUEST_SCRIPT_HEADER - 1;
            memcpy(line, data, *line_length);
        }
    } else error = linux_memory_load(candidate, data, elf, bias);
    if (file.upper) munmap((void *)data, size);
    return error;
}

static void reset_signal_actions(void) {
    LinuxSignalAction action = {0};
    for (uint64_t pending = caught_signals; pending; pending &= pending - 1) {
        int number = __builtin_ctzll(pending) + 1;
        if (syscall(SYS_rt_sigaction, number, &action, NULL, sizeof(uint64_t))) abort();
    }
    nondefault_signals &= ~caught_signals;
    caught_signals = 0;
}

static int start_image(const char *path, size_t argc, char **argv, size_t envc, char **envp,
                       GuestAddress *entry, GuestAddress *sp) {
    uintptr_t base = memory.base == arena ? arena + LINUX_GUEST_IMAGE_SIZE : arena;
    LinuxMemory candidate;
    linux_memory_init(&candidate, base, memory.guest.page_size);
    ElfImage image = {0}, loader = {0};
    GuestAddress image_bias, interpreter_base = {0};
    enum { SCRIPT_LIMIT = 4 };
    char lines[SCRIPT_LIMIT][GUEST_SCRIPT_HEADER];
    char **script_argv = NULL;
    const char *program = path;
    int error;
    for (unsigned depth = 0;; ++depth) {
        char *line = depth < SCRIPT_LIMIT ? lines[depth] : NULL;
        size_t size = 0;
        error = load_image(program, &candidate, &image, &image_bias, line, &size);
        if (error != -ENOEXEC) break;
        if (!line) { error = -ELOOP; break; }
        char *interpreter, *option;
        error = guest_exec_script(line, size, &interpreter, &option);
        if (error) break;
        if (!script_argv) {
            script_argv = malloc((argc + 2 * SCRIPT_LIMIT) * sizeof(*argv));
            if (!script_argv) { error = -ENOMEM; break; }
            memcpy(script_argv, argv, argc * sizeof(*argv));
            argv = script_argv;
        }
        size_t extra = option ? 2 : 1;
        memmove(argv + 1 + extra, argv + 1, (argc - 1) * sizeof(*argv));
        argv[0] = interpreter;
        if (option) argv[1] = option;
        argv[extra] = (char *)program;
        argc += extra;
        program = interpreter;
    }
    if (error) goto done;
    if (image.interpreter) {
        error = load_image(image.interpreter, &candidate, &loader, &interpreter_base, NULL, NULL);
        if (error) goto done;
        if (loader.interpreter) { error = -ENOEXEC; goto done; }
    }
    uint64_t bottom = base + LINUX_GUEST_IMAGE_SIZE - STACK_SIZE;
    int64_t address = linux_memory_map(&candidate, (uint64_t[6]){
        bottom, STACK_SIZE, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_FIXED_NOREPLACE}, -1, NULL, 0, 0);
    if (address < 0) { error = (int)address; goto done; }
    GuestRegion stack = {.start = {bottom}, .size = STACK_SIZE, .permissions = GUEST_READ | GUEST_WRITE};
    unsigned char random[16];
    if (random_bytes(random, sizeof(random))) { error = -EIO; goto done; }
    if (guest_initial_stack(&image, stack, (unsigned char *)(uintptr_t)bottom, candidate.guest.page_size,
                            interpreter_base, (GuestAddress){0}, getauxval(AT_HWCAP), random,
                            path, argc, argv, envc, envp, sp)) {
        error = -E2BIG;
        goto done;
    }
    *entry = image.interpreter ? loader.entry : image.entry;
    kernel_vfs_set_process_info(&vmia_linux_files.vfs, program, argc, argv);
    guest_fd_close_on_exec(&vmia_linux_files.table);
    reset_signal_actions();
    if (memory.pager.pages) {
        struct sigaction action = {.sa_handler = SIG_DFL};
        if (sigaction(SIGSEGV, &action, NULL)) abort();
    }
    linux_memory_reset(&memory);
    memory = candidate;
done:
    free(script_argv);
    if (error) linux_memory_reset(&candidate);
    elf_plan_destroy(&loader);
    elf_plan_destroy(&image);
    return error;
}

static int64_t exec_guest(const uint64_t args[6]) {
    if (live_threads != 1) return -ENOSYS;
    char path[KERNEL_VFS_PATH_MAX];
    int dir_required;
    int result = linux_path(&vmia_linux_files, KERNEL_AT_FDCWD, args[0], path, &dir_required);
    if (result) return result;
    if (dir_required) return -ENOTDIR;
    char **argv = malloc(2 * EXEC_VECTOR_LIMIT * sizeof(*argv));
    char *text = malloc(EXEC_TEXT_LIMIT);
    if (!argv || !text) { free(argv); free(text); return -ENOMEM; }
    char **envp = argv + EXEC_VECTOR_LIMIT;
    char *cursor = text;
    size_t remaining = EXEC_TEXT_LIMIT, argc = 0, envc = 0;
    result = guest_copy_string_vector(&memory.guest, args[1], argv, EXEC_VECTOR_LIMIT,
                                      &cursor, &remaining, &argc);
    if (!result) result = guest_copy_string_vector(&memory.guest, args[2], envp, EXEC_VECTOR_LIMIT,
                                                    &cursor, &remaining, &envc);
    if (!result && !argc) argv[argc++] = "";
    GuestAddress entry, sp;
    if (!result) result = start_image(path, argc, argv, envc, envp, &entry, &sp);
    free(argv);
    free(text);
    if (result) return result;
    thread->guest_tls = 0;
    thread->clear_tid = 0;
    ucontext_t *interrupted = thread->interrupted;
#if defined(__aarch64__)
    memset(interrupted->uc_mcontext.regs, 0, sizeof(interrupted->uc_mcontext.regs));
    interrupted->uc_mcontext.pc = entry.value;
    interrupted->uc_mcontext.sp = sp.value;
#else
    greg_t *registers = interrupted->uc_mcontext.gregs;
    memset(registers, 0, (REG_RIP + 1) * sizeof(*registers));
    registers[REG_RIP] = entry.value;
    registers[REG_RSP] = sp.value;
    registers[REG_EFL] = 0x202;
#endif
    return 0;
}

static int64_t exec_session_guest(const uint64_t args[6]) {
    if (!linux_session || launch_mode->restore_input) return exec_guest(args);
    pthread_mutex_lock(&linux_session->gate);
    SessionCheckpointPhase phase = linux_session->core.phase;
    int64_t result = phase == SESSION_RUNNING || phase == SESSION_ABORTED ? exec_guest(args) : -EBUSY;
    pthread_mutex_unlock(&linux_session->gate);
    return result;
}

static int64_t map_guest(const uint64_t args[6]) {
    if (args[3] & MAP_ANONYMOUS) return linux_memory_map(&memory, args, -1, NULL, 0, 0);
    const GuestFdResource *file = guest_fd_get(&vmia_linux_files.table, (int32_t)args[4]);
    if (!file) return -EBADF;
    const VmTarEntry *entry = linux_tar_file(file);
    if (entry) {
        if (file->ops->get_flags(file->metadata) & KOPEN_PATH) return -EBADF;
        if (entry->type != VM_TAR_FILE) return -ENODEV;
        return linux_memory_map(&memory, args, -1, entry->data, entry->size,
                                (uint64_t)(entry - vmia_linux_files.tar->entries) + 1);
    }
    int fd = linux_native_fd(file);
    if (fd < 0) return -ENODEV;
    if (linux_session && !launch_mode->restore_input && (args[3] & MAP_TYPE) == MAP_SHARED) {
        int error = linux_session_track_mapping(fd);
        if (error) return error;
    }
    return linux_memory_map(&memory, args, fd, NULL, 0, 0);
}

static LinuxThread *allocate_thread(void) {
    const size_t span = VMIA_LINUX_SIGNAL_STACK_SIZE;
    void *memory_block = mmap(NULL, 2 * span, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory_block == MAP_FAILED) return NULL;
    uintptr_t first = (uintptr_t)memory_block;
    uintptr_t base = (first + span - 1) & ~(uintptr_t)(span - 1);
    if (base != first) munmap(memory_block, base - first);
    munmap((void *)(base + span), first + span - base);
    if (mprotect((void *)(base + memory.guest.page_size), memory.guest.page_size, PROT_NONE)) {
        int error = errno;
        munmap((void *)base, span);
        errno = error;
        return NULL;
    }
    return (LinuxThread *)base;
}

static int attach_thread(LinuxThread *context) {
#if defined(__aarch64__)
    __asm__ volatile("mrs %0, tpidr_el0" : "=r"(context->host_tls));
#else
    if (syscall(SYS_arch_prctl, ARCH_GET_FS, &context->host_tls)) return -errno;
#endif
    size_t offset = 2 * memory.guest.page_size;
    stack_t alt = {.ss_sp = (char *)context + offset, .ss_size = VMIA_LINUX_SIGNAL_STACK_SIZE - offset};
    if (sigaltstack(&alt, NULL)) return -errno;
    thread = context;
    thread->guest_tid = (uint32_t)gettid();
    return 0;
}

static void post_thread_gate(_Atomic int *gate, int status) {
    atomic_store_explicit(gate, status, memory_order_release);
    syscall(SYS_futex, gate, FUTEX_WAKE_PRIVATE, 1, NULL, NULL, 0);
}

static int wait_thread_gate(_Atomic int *gate) {
    int status;
    while (!(status = atomic_load_explicit(gate, memory_order_acquire)))
        syscall(SYS_futex, gate, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
    return status;
}

static void reap_threads(void) {
    while (retired_threads) {
        LinuxThread *retired = retired_threads;
        retired_threads = retired->retired_next;
        pthread_join(retired->worker, NULL);
        munmap(retired, VMIA_LINUX_SIGNAL_STACK_SIZE);
    }
}

static void release_session_thread(unsigned slot) {
    pthread_mutex_lock(&linux_session->gate);
    linux_session->slots[linux_session_worker][slot].host_tid = 0;
    if (!slot) session_checkpoint_abort(&linux_session->core, -ECANCELED);
    session_checkpoint_exit(&linux_session->core, 1);
    pthread_cond_broadcast(&linux_session->changed);
    pthread_mutex_unlock(&linux_session->gate);
}

static void *start_thread(void *argument) {
    LinuxThread *child = argument;
    int error = attach_thread(child);
    if (!error) error = request_resume();
    if (child->restore_record) abort_session(error);
    post_thread_gate(&child->ready, error);
    return NULL;
}

static int tid_address(uint64_t address) {
    return !(address & (sizeof(uint32_t) - 1)) && valid_memory(address, sizeof(uint32_t), GUEST_WRITE);
}

static int64_t clone_thread(const uint64_t args[6]) {
    const uint64_t thread_flags = CLONE_VM | CLONE_FS | CLONE_FILES | CLONE_SIGHAND | CLONE_THREAD;
    const uint64_t optional = CLONE_SYSVSEM | CLONE_SETTLS | CLONE_PARENT_SETTID |
                              CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID | CLONE_DETACHED;
    uint64_t flags = args[0], stack = args[1], parent_tid = args[2];
    if ((launch_mode->checkpoint_output && !linux_session) || (linux_session && launch_mode->restore_input) ||
        (flags & thread_flags) != thread_flags ||
        (flags & ~(thread_flags | optional))) return -ENOSYS;
    if (!stack || !valid_memory(stack - 1, 1, GUEST_WRITE)) return -EINVAL;
#if defined(__aarch64__)
    if (stack & 15) return -EINVAL;
    uint64_t tls = args[3], child_tid = args[4];
#else
    uint64_t child_tid = args[3], tls = args[4];
#endif
    if ((flags & CLONE_PARENT_SETTID) && !tid_address(parent_tid)) return -EFAULT;
    if ((flags & CLONE_CHILD_SETTID) && !tid_address(child_tid)) return -EFAULT;
    if (!(flags & CLONE_SETTLS)) tls = thread->guest_tls;

    LinuxThread *child = allocate_thread();
    if (!child) return -errno;
    if (linux_session) {
        pthread_mutex_lock(&linux_session->gate);
        LinuxSessionWaitSlot *slots = linux_session->slots[linux_session_worker];
        unsigned slot = 1;
        while (slot < LINUX_SESSION_THREADS && slots[slot].host_tid) ++slot;
        int error = slot == LINUX_SESSION_THREADS ? -EAGAIN : session_checkpoint_add_thread(&linux_session->core);
        if (!error) {
            slots[slot].host_tid = -1;
            child->session_slot = slot;
        }
        pthread_mutex_unlock(&linux_session->gate);
        if (error) {
            munmap(child, VMIA_LINUX_SIGNAL_STACK_SIZE);
            return error;
        }
    }
    child->clone_frame = thread->interrupted;
    child->clone_stack = stack;
    child->clone_tls = tls;
    memcpy(&child->signal_mask, &thread->interrupted->uc_sigmask, sizeof(child->signal_mask));
    child->clear_tid = (flags & CLONE_CHILD_CLEARTID) ? child_tid : 0;
    int error = -pthread_create(&child->worker, NULL, start_thread, child);
    if (error) {
        if (linux_session) release_session_thread(child->session_slot);
        munmap(child, VMIA_LINUX_SIGNAL_STACK_SIZE);
        return error;
    }
    int tid = wait_thread_gate(&child->ready);
    if (tid < 0) {
        if (linux_session) release_session_thread(child->session_slot);
        pthread_join(child->worker, NULL);
        munmap(child, VMIA_LINUX_SIGNAL_STACK_SIZE);
        return tid;
    }
    if (flags & CLONE_PARENT_SETTID) __atomic_store_n((uint32_t *)(uintptr_t)parent_tid, (uint32_t)tid, __ATOMIC_RELEASE);
    if (flags & CLONE_CHILD_SETTID) __atomic_store_n((uint32_t *)(uintptr_t)child_tid, (uint32_t)tid, __ATOMIC_RELEASE);
    ++live_threads;
    child->active_next = active_threads;
    active_threads = child;
    if (linux_session) {
        pthread_mutex_lock(&linux_session->gate);
        linux_session->slots[linux_session_worker][child->session_slot].host_tid = tid;
        pthread_mutex_unlock(&linux_session->gate);
    }
    post_thread_gate(&child->release, 1);
    return tid;
}

static void initialize_fork_child(const uint64_t args[6]) {
#if defined(__aarch64__)
    uint64_t child_tid = args[4];
#else
    uint64_t child_tid = args[3];
#endif
    thread->guest_tid = (uint32_t)gettid();
    thread->clear_tid = (args[0] & CLONE_CHILD_CLEARTID) ? child_tid : 0;
    // Linux writes the TID in the child and ignores an invalid child TID address.
    if ((args[0] & CLONE_CHILD_SETTID) && valid_memory(child_tid, sizeof(uint32_t), GUEST_WRITE))
        memcpy((void *)(uintptr_t)child_tid, &thread->guest_tid, sizeof(uint32_t));
}

static int64_t fork_guest(const uint64_t args[6]) {
    const uint64_t child_tid_flags = CLONE_CHILD_SETTID | CLONE_CHILD_CLEARTID;
    if (args[0] & CLONE_THREAD) return clone_thread(args);
    if ((launch_mode->checkpoint_output && !linux_session) || (linux_session && launch_mode->restore_input) ||
        (args[0] & ~child_tid_flags) != SIGCHLD || args[1]) return -ENOSYS;
    if (live_threads != 1) return -EAGAIN;
    if (!linux_session) {
        int64_t child = native_result(fork());
        if (!child) initialize_fork_child(args);
        return child;
    }
    pthread_mutex_lock(&linux_session->gate);
    int index = session_checkpoint_add_worker(&linux_session->core, LINUX_SESSION_WORKERS);
    if (index < 0) {
        pthread_mutex_unlock(&linux_session->gate);
        return index;
    }
    uint32_t parent = (uint32_t)getpid();
    int64_t child = native_result(fork());
    if (!child) {
        // The parent publishes the guest identity before the fork returns.
        pthread_mutex_lock(&linux_session->gate);
        linux_session_worker = (unsigned)index;
        pthread_mutex_unlock(&linux_session->gate);
        initialize_fork_child(args);
        return 0;
    }
    if (child < 0) {
        --linux_session->core.threads;
        --linux_session->core.workers;
    } else {
        linux_session->host_pid[index] = (int32_t)child;
        linux_session->slots[index][0].host_tid = (int32_t)child;
        linux_session->header.worker[index] = (LinuxSessionWorker){.pid = (uint32_t)child, .parent = parent};
    }
    pthread_mutex_unlock(&linux_session->gate);
    return child;
}

static int64_t wait_guest(const uint64_t args[6]) {
    if ((args[1] && !valid_memory(args[1], sizeof(int), GUEST_WRITE)) ||
        (args[3] && !valid_memory(args[3], sizeof(struct rusage), GUEST_WRITE))) return -EFAULT;
    int status;
    struct rusage usage;
    pid_t target = (pid_t)args[0];
    if (linux_session && launch_mode->restore_input) {
        if (target < -1 || !target) return -ENOSYS;
        if (target > 0) {
            pid_t host = 0;
            for (unsigned i = 1; i < linux_session->header.workers; ++i)
                if (linux_session->header.worker[i].pid == (uint32_t)target &&
                    linux_session->header.worker[i].parent == (uint32_t)pid())
                    host = linux_session->host_pid[i];
            if (!host) return -ECHILD;
            target = host;
        }
    }
    pthread_mutex_unlock(&process_lock);
    int64_t result = native_result(wait4(target, args[1] ? &status : NULL, (int)args[2],
                                         args[3] ? &usage : NULL));
    pthread_mutex_lock(&process_lock);
    if (result <= 0) return result;
    if (args[1]) {
        if (!valid_memory(args[1], sizeof(status), GUEST_WRITE)) return -EFAULT;
        memcpy((void *)(uintptr_t)args[1], &status, sizeof(status));
    }
    if (args[3]) {
        if (!valid_memory(args[3], sizeof(usage), GUEST_WRITE)) return -EFAULT;
        memcpy((void *)(uintptr_t)args[3], &usage, sizeof(usage));
    }
    if (linux_session && launch_mode->restore_input)
        for (unsigned i = 1; i < linux_session->header.workers; ++i)
            if (linux_session->host_pid[i] == result) return linux_session->header.worker[i].pid;
    return result;
}

static void futex_key(uint64_t address, int private, GuestBacking *backing, uint64_t *position) {
    *backing = (GuestBacking){UINT64_MAX, linux_session_worker + 1};
    *position = address;
    size_t index;
    if (private || !mm_find_region(&memory.guest, address, &index)) return;
    const GuestRegion *region = &memory.guest.regions[index];
    if (!(region->flags & GUEST_MAP_SHARED) || !region->backing.inode) return;
    *backing = region->backing;
    *position = region->offset + (address - region->start.value);
}

static int futex_deadline(const LinuxSessionWait *wait, struct timespec *until);

static int64_t session_futex_wake(uint64_t address, int private, uint32_t mask, int count) {
    if (count <= 0) return 0;
    GuestBacking backing;
    uint64_t position;
    futex_key(address, private, &backing, &position);
    pthread_mutex_lock(&linux_session->gate);
    int woken = 0;
    while (woken < count) {
        LinuxSessionWaitSlot *first = NULL;
        for (unsigned i = 0; i < linux_session->core.workers; ++i) {
            for (unsigned j = 0; j < LINUX_SESSION_THREADS; ++j) {
                LinuxSessionWaitSlot *slot = &linux_session->slots[i][j];
                if (slot->record.kind != SESSION_WAIT_FUTEX || slot->record.completed ||
                    !!(slot->record.flags & SESSION_WAIT_PRIVATE) != private || !(slot->record.mask & mask) ||
                    slot->backing.device != backing.device || slot->backing.inode != backing.inode ||
                    slot->position != position) continue;
                struct timespec unused;
                if ((slot->record.flags & SESSION_WAIT_TIMED) && futex_deadline(&slot->record, &unused)) continue;
                if (!first || slot->record.order < first->record.order) first = slot;
            }
        }
        if (!first) break;
        first->record.completed = 1;
        ++woken;
    }
    if (woken) pthread_cond_broadcast(&linux_session->changed);
    pthread_mutex_unlock(&linux_session->gate);
    return woken;
}

static int futex_deadline(const LinuxSessionWait *wait, struct timespec *until) {
    struct timespec now;
    int realtime = (wait->flags & SESSION_WAIT_REALTIME) != 0;
    if (clock_gettime(realtime ? CLOCK_REALTIME : CLOCK_MONOTONIC, &now)) return -errno;
    if (now.tv_sec > wait->deadline_sec ||
        (now.tv_sec == wait->deadline_sec && now.tv_nsec >= wait->deadline_nsec)) return -ETIMEDOUT;
    if (!realtime) {
        *until = (struct timespec){wait->deadline_sec, wait->deadline_nsec};
        return 0;
    }
    // The session condition uses CLOCK_MONOTONIC. Recheck wall clock waits
    // periodically so clock adjustments still affect a realtime deadline.
    long delay = SESSION_WAIT_POLL_MS * 1000000;
    if (wait->deadline_sec - now.tv_sec <= 1) {
        int64_t left = (wait->deadline_sec - now.tv_sec) * INT64_C(1000000000) + wait->deadline_nsec - now.tv_nsec;
        if (left < delay) delay = (long)left;
    }
    if (clock_gettime(CLOCK_MONOTONIC, until)) return -errno;
    until->tv_nsec += delay;
    if (until->tv_nsec >= 1000000000) {
        until->tv_nsec -= 1000000000;
        ++until->tv_sec;
    }
    return 0;
}

static int session_futex_wait(const KernelBlockHooks *hooks) {
    LinuxSessionWait *wait = &session_slot()->record;
    int result = 0;
    pthread_mutex_lock(&linux_session->gate);
    for (;;) {
        if (source_session() && linux_session->core.phase == SESSION_FREEZING) {
            pthread_mutex_unlock(&linux_session->gate);
            stop_session(thread->interrupted);
            pthread_mutex_lock(&linux_session->gate);
        }
        if (wait->completed) break;
        struct timespec until;
        if ((wait->flags & SESSION_WAIT_TIMED) && (result = futex_deadline(wait, &until))) break;
        // With the session gate held, publishing the wait and going to sleep
        // cannot race a guest wake or a host freeze request.
        hooks->unlock_before_sleep(hooks->ctx);
        int error = wait->flags & SESSION_WAIT_TIMED
            ? pthread_cond_timedwait(&linux_session->changed, &linux_session->gate, &until)
            : pthread_cond_wait(&linux_session->changed, &linux_session->gate);
        pthread_mutex_unlock(&linux_session->gate);
        hooks->lock_after_sleep(hooks->ctx);
        pthread_mutex_lock(&linux_session->gate);
        if (error && error != ETIMEDOUT) { result = -error; break; }
    }
    *wait = (LinuxSessionWait){0};
    pthread_mutex_unlock(&linux_session->gate);
    return result;
}

static int64_t session_futex(const uint64_t args[6], unsigned command, const struct timespec *timeout) {
    unsigned operation = (unsigned)args[1];
    if (command != FUTEX_WAIT && command != FUTEX_WAIT_BITSET &&
        command != FUTEX_WAKE && command != FUTEX_WAKE_BITSET) return -ENOSYS;
    int realtime = (operation & FUTEX_CLOCK_REALTIME) != 0;
    int private = (operation & FUTEX_PRIVATE_FLAG) != 0;
    uint32_t mask = command == FUTEX_WAIT_BITSET || command == FUTEX_WAKE_BITSET ? (uint32_t)args[5] : UINT32_MAX;
    if ((args[0] & 3) || !mask) return -EINVAL;
    if (realtime && command != FUTEX_WAIT_BITSET) return -ENOSYS;
    if (command == FUTEX_WAKE || command == FUTEX_WAKE_BITSET)
        return session_futex_wake(args[0], private, mask, (int32_t)args[2]);
    LinuxSessionWait record = {.kind = SESSION_WAIT_FUTEX, .address = args[0], .expected = (uint32_t)args[2],
        .mask = mask, .flags = (private ? SESSION_WAIT_PRIVATE : 0) | (realtime ? SESSION_WAIT_REALTIME : 0)};
    if (timeout) {
        if (timeout->tv_sec < 0 || timeout->tv_nsec < 0 || timeout->tv_nsec >= 1000000000) return -EINVAL;
        record.flags |= SESSION_WAIT_TIMED;
        record.deadline_sec = timeout->tv_sec;
        record.deadline_nsec = timeout->tv_nsec;
        if (command == FUTEX_WAIT) {
            struct timespec now;
            if (clock_gettime(CLOCK_MONOTONIC, &now)) return -errno;
            record.deadline_nsec += now.tv_nsec;
            int carry = record.deadline_nsec >= 1000000000;
            if (carry) record.deadline_nsec -= 1000000000;
            record.deadline_sec = record.deadline_sec > INT64_MAX - now.tv_sec - carry ?
                INT64_MAX : record.deadline_sec + now.tv_sec + carry;
        }
    }
    LinuxSessionWaitSlot *slot = session_slot();
    pthread_mutex_lock(&linux_session->gate);
    if (__atomic_load_n((const uint32_t *)(uintptr_t)args[0], __ATOMIC_SEQ_CST) != record.expected) {
        pthread_mutex_unlock(&linux_session->gate);
        return -EAGAIN;
    }
    record.order = ++linux_session->wait_sequence;
    futex_key(record.address, private, &slot->backing, &slot->position);
    slot->record = record;
    pthread_mutex_unlock(&linux_session->gate);
    return session_futex_wait(&vmia_linux_block_hooks);
}

static int64_t futex_guest(const uint64_t args[6]) {
    unsigned operation = (unsigned)args[1];
    unsigned command = operation & ~(unsigned)(FUTEX_PRIVATE_FLAG | FUTEX_CLOCK_REALTIME);
    if (command != FUTEX_WAIT && command != FUTEX_WAIT_BITSET && command != FUTEX_WAKE &&
        command != FUTEX_WAKE_BITSET && command != FUTEX_REQUEUE && command != FUTEX_CMP_REQUEUE &&
        command != FUTEX_WAKE_OP) return -ENOSYS;
    if (!valid_memory(args[0], sizeof(uint32_t), GUEST_READ)) return -EFAULT;
    if (command == FUTEX_REQUEUE || command == FUTEX_CMP_REQUEUE || command == FUTEX_WAKE_OP) {
        unsigned access = command == FUTEX_WAKE_OP ? GUEST_READ | GUEST_WRITE : GUEST_READ;
        if (!valid_memory(args[4], sizeof(uint32_t), access)) return -EFAULT;
    }
    struct timespec timeout;
    uintptr_t fourth = args[3];
    int timed_wait = fourth && (command == FUTEX_WAIT || command == FUTEX_WAIT_BITSET);
    if (timed_wait) {
        if (!valid_memory(fourth, sizeof(timeout), GUEST_READ)) return -EFAULT;
        memcpy(&timeout, (const void *)fourth, sizeof(timeout));
        fourth = (uintptr_t)&timeout;
    }
    if (linux_session) return session_futex(args, command, timed_wait ? &timeout : NULL);
    pthread_mutex_unlock(&process_lock);
    int64_t result = native_result(syscall(SYS_futex, args[0], operation, (unsigned)args[2], fourth,
                                           args[4], (unsigned)args[5]));
    pthread_mutex_lock(&process_lock);
    return result;
}

static int64_t signal_action(const uint64_t args[6]) {
    LinuxSignalAction request, previous;
    if (!args[0] || args[0] > 64 || args[0] == SIGSYS || (linux_session && args[0] == SESSION_FREEZE_SIGNAL) ||
        args[3] != sizeof(uint64_t)) return -EINVAL;
    if ((args[1] && !valid_memory(args[1], sizeof(request), GUEST_READ)) ||
        (args[2] && !valid_memory(args[2], sizeof(previous), GUEST_WRITE))) return -EFAULT;
    const uint64_t syscall_signal = UINT64_C(1) << (SIGSYS - 1);
    if (memory.pager.pages && args[0] == SIGSEGV) {
        if (args[1]) {
            memcpy(&request, (const void *)(uintptr_t)args[1], sizeof(request));
            if (request.handler || request.flags || request.restorer || request.mask) return -ENOTSUP;
        }
        if (args[2]) memset((void *)(uintptr_t)args[2], 0, sizeof(previous));
        return 0;
    }
    if (args[1]) {
        memcpy(&request, (const void *)(uintptr_t)args[1], sizeof(request));
        if (request.handler > 1 && !valid_memory(request.handler, 1, GUEST_EXEC)) return -EFAULT;
        // The alternate signal stack belongs to the syscall bridge.
        if (request.flags & SA_ONSTACK) return -ENOSYS;
        if (request.restorer && !valid_memory(request.restorer, 1, GUEST_EXEC)) return -EFAULT;
        request.mask &= ~syscall_signal;
    }
    long result = syscall(SYS_rt_sigaction, (int)args[0], args[1] ? &request : NULL,
                          args[2] ? &previous : NULL, sizeof(uint64_t));
    if (result < 0) return -errno;
    if (args[1]) {
        uint64_t bit = UINT64_C(1) << (args[0] - 1);
        if (request.handler > 1) caught_signals |= bit;
        else caught_signals &= ~bit;
        if (request.handler || request.flags || request.mask) nondefault_signals |= bit;
        else nondefault_signals &= ~bit;
    }
    if (args[2]) memcpy((void *)(uintptr_t)args[2], &previous, sizeof(previous));
    return 0;
}

static int64_t signal_mask(const uint64_t args[6]) {
    uint64_t current, mask;
    ucontext_t *interrupted = thread->interrupted;
    if (args[3] != sizeof(mask)) return -EINVAL;
    if ((args[1] && !valid_memory(args[1], sizeof(mask), GUEST_READ)) ||
        (args[2] && !valid_memory(args[2], sizeof(current), GUEST_WRITE))) return -EFAULT;
    memcpy(&current, &interrupted->uc_sigmask, sizeof(current));
    if (args[1]) {
        memcpy(&mask, (const void *)(uintptr_t)args[1], sizeof(mask));
        if (args[0] == SIG_BLOCK) mask |= current;
        else if (args[0] == SIG_UNBLOCK) mask = current & ~mask;
        else if (args[0] != SIG_SETMASK) return -EINVAL;
        mask &= ~((UINT64_C(1) << (SIGSYS - 1)) | (UINT64_C(1) << (SIGKILL - 1)) |
                  (UINT64_C(1) << (SIGSTOP - 1)));
        if (linux_session) mask &= ~(UINT64_C(1) << (SESSION_FREEZE_SIGNAL - 1));
        if (memory.pager.pages) mask &= ~(UINT64_C(1) << (SIGSEGV - 1));
        memcpy(&interrupted->uc_sigmask, &mask, sizeof(mask));
    }
    if (args[2]) memcpy((void *)(uintptr_t)args[2], &current, sizeof(current));
    return 0;
}

static int64_t sleep_guest(uint64_t request, uint64_t remaining) {
    struct timespec delay, left;
    if (!valid_memory(request, sizeof(delay), GUEST_READ) ||
        (remaining && !valid_memory(remaining, sizeof(left), GUEST_WRITE))) return -EFAULT;
    memcpy(&delay, (const void *)(uintptr_t)request, sizeof(delay));
    pthread_mutex_unlock(&process_lock);
    int64_t result = native_result(nanosleep(&delay, remaining ? &left : NULL));
    pthread_mutex_lock(&process_lock);
    if (result == -EINTR && remaining) {
        if (!valid_memory(remaining, sizeof(left), GUEST_WRITE)) return -EFAULT;
        memcpy((void *)(uintptr_t)remaining, &left, sizeof(left));
    }
    return result;
}

static int64_t guest_operation(GuestOperation op, const uint64_t args[6]) {
    switch (op) {
    case GUEST_MMAP: return map_guest(args);
    case GUEST_MPROTECT: return linux_memory_protect(&memory, args[0], args[1], args[2]);
    case GUEST_MUNMAP: return linux_memory_unmap(&memory, args[0], args[1]);
    case GUEST_BRK: return (int64_t)linux_memory_brk(&memory, args[0]);
    case GUEST_GETPID: return pid();
    case GUEST_GETPPID: return ppid();
    case GUEST_GETTID: return thread->guest_tid;
    case GUEST_YIELD: return native_result(sched_yield());
    case GUEST_SET_TID_ADDRESS:
        thread->clear_tid = args[0];
        return thread->guest_tid;
    case GUEST_FORK: case GUEST_CLONE_THREAD: return fork_guest(args);
    case GUEST_FUTEX: return futex_guest(args);
    case GUEST_WAIT: return wait_guest(args);
    case GUEST_EXECVE: return exec_session_guest(args);
    case GUEST_PIPE: return linux_files_pipe(&vmia_linux_files, args[0], args[1]);
    case GUEST_MEMFD_CREATE: return linux_files_memfd(&vmia_linux_files, args[0], args[1]);
    case GUEST_SIGACTION: return signal_action(args);
    case GUEST_SIGMASK: return signal_mask(args);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES:
        return linux_clock_operation(&memory.guest, op, args, clock_sample);
    case GUEST_GETRANDOM:
        if (!valid_memory(args[0], (size_t)args[1], GUEST_WRITE)) return -EFAULT;
        return native_result(getrandom((void *)(uintptr_t)args[0], (size_t)args[1], (unsigned)args[2]));
    case GUEST_NANOSLEEP: return sleep_guest(args[0], args[1]);
    case GUEST_GETTIMEOFDAY:
        if ((args[0] && !valid_memory(args[0], sizeof(struct timeval), GUEST_WRITE)) ||
            (args[1] && !valid_memory(args[1], sizeof(struct timezone), GUEST_WRITE))) return -EFAULT;
        return native_result(syscall(SYS_gettimeofday, args[0], args[1]));
#if defined(__x86_64__)
    case GUEST_ARCH_PRCTL:
        if (args[0] == ARCH_SET_FS) {
            if (args[1] && !valid_memory(args[1], 1, GUEST_READ)) return -EINVAL;
            thread->guest_tls = args[1];
            return 0;
        }
        if (args[0] == ARCH_GET_FS) {
            if (!valid_memory(args[1], sizeof(uint64_t), GUEST_WRITE)) return -EFAULT;
            memcpy((void *)(uintptr_t)args[1], &thread->guest_tls, sizeof(uint64_t));
            return 0;
        }
        if (args[0] == LINUX_ARCH_REQ_XCOMP_PERM)
            return native_result(syscall(SYS_arch_prctl, args[0], args[1]));
        if (args[0] == LINUX_ARCH_GET_XCOMP_SUPP || args[0] == LINUX_ARCH_GET_XCOMP_PERM) {
            if (!valid_memory(args[1], sizeof(uint64_t), GUEST_WRITE)) return -EFAULT;
            return native_result(syscall(SYS_arch_prctl, args[0], (void *)(uintptr_t)args[1]));
        }
        return -EINVAL;
#endif
    case GUEST_OPENAT: case GUEST_FSTAT: case GUEST_STATAT: case GUEST_STATX:
    case GUEST_STATFS: case GUEST_FSTATFS:
    case GUEST_PREAD: case GUEST_PWRITE: case GUEST_LSEEK: case GUEST_FCNTL: case GUEST_IOCTL:
    case GUEST_FTRUNCATE: case GUEST_GETDENTS: case GUEST_ACCESSAT: case GUEST_GETCWD: case GUEST_CHDIR:
    case GUEST_READLINKAT: case GUEST_MKDIRAT: case GUEST_UNLINKAT:
    case GUEST_RENAMEAT: case GUEST_LINKAT: case GUEST_SYMLINKAT: case GUEST_FCHDIR:
    case GUEST_FCHMODAT: case GUEST_FCHMOD: case GUEST_UTIMENSAT: case GUEST_FSYNC: case GUEST_FLOCK:
        return linux_file_operation(&vmia_linux_files, op, args);
    case GUEST_SOCKET: case GUEST_CONNECT: case GUEST_BIND: case GUEST_GETSOCKNAME: case GUEST_GETPEERNAME:
    case GUEST_SENDTO: case GUEST_RECVFROM: case GUEST_SENDMSG: case GUEST_RECVMSG:
    case GUEST_SETSOCKOPT: case GUEST_GETSOCKOPT: case GUEST_SHUTDOWN: case GUEST_LISTEN: case GUEST_ACCEPT4:
        return linux_socket_operation(&vmia_linux_files, op, args);
    case GUEST_UMASK: return umask((mode_t)args[0] & 0777u);
    default: return -ENOSYS;
    }
}

static uint32_t stdio_slots(const GuestFdTable *table) {
    return (uint32_t)(table->used_bitmap[0] & 7);
}

static const char *checkpoint_unsupported_resources(const LinuxFiles *fs) {
    if (nondefault_signals) return "custom signal dispositions";
    if (fs->vfs.next_ino != initial_vfs_ino) return "modified temporary filesystem";
    if (fs->table.used_bitmap[0] & ~UINT64_C(7)) return "open guest descriptors beyond standard streams";
    for (size_t i = 1; i < GUEST_FD_BITMAP_WORDS; ++i) {
        if (fs->table.used_bitmap[i]) return "open guest descriptors beyond standard streams";
    }
    for (int i = 0; i < 3; ++i) {
        if (guest_fd_file(&fs->table, i) != initial_stdio[i]) return "changed standard descriptors";
        if (initial_stdio[i] && (guest_fd_get_flags(&fs->table, i) ||
            fcntl(linux_native_fd(guest_fd_get(&fs->table, i)), F_GETFL) != initial_stdio_flags[i]))
            return "changed standard descriptor flags";
    }
    sigset_t pending;
    uint64_t bits;
    if (sigpending(&pending)) return "unavailable pending signal state";
    memcpy(&bits, &pending, sizeof(bits));
    return bits ? "pending signals" : NULL;
}

static int checkpoint_guest(const char **unsupported) {
    LinuxFiles *fs = &vmia_linux_files;
    *unsupported = checkpoint_unsupported_resources(fs);
    if (*unsupported) return -ENOTSUP;
    LinuxCheckpointState state = {0};
    int error = linux_registers_capture(&state.registers, &state.xsave, thread->interrupted, thread->guest_tls);
    if (error) {
        if (error == -ENOTSUP) *unsupported = "guest register state";
        return error;
    }
    memcpy(&state.signal_mask, &thread->interrupted->uc_sigmask, sizeof(state.signal_mask));
    state.umask = umask(0);
    umask(state.umask);
    state.stdio_mask = stdio_slots(&fs->table);
    state.cmdline_len = (uint32_t)fs->vfs.cmdline_len;
    strcpy(state.cwd, fs->cwd);
    strcpy(state.state_path, fs->state.path);
    strcpy(state.exe_path, fs->vfs.exe_path);
    memcpy(state.cmdline, fs->vfs.cmdline, state.cmdline_len);
    error = linux_checkpoint_save(launch_mode->checkpoint_output, machine, &launch_mode->bundle,
                                  arena, &memory, &state);
    linux_xsave_clear(&state.xsave);
    if (error == -ENOTSUP) *unsupported = "guest register addresses or mapping types";
    return error;
}

static void abort_session(int error) {
    pthread_mutex_lock(&linux_session->gate);
    session_checkpoint_abort(&linux_session->core, error);
    pthread_cond_broadcast(&linux_session->changed);
    pthread_mutex_unlock(&linux_session->gate);
}

static int save_thread_wait(LinuxSessionThread *saved, const LinuxThread *member) {
    const LinuxSessionWaitSlot *slot = &linux_session->slots[linux_session_worker][member->session_slot];
    *saved = member->saved;
    saved->wait = slot->record;
    if (saved->wait.kind != SESSION_WAIT_FUTEX || saved->wait.completed) return 0;
    GuestBacking backing;
    uint64_t position;
    futex_key(saved->wait.address, saved->wait.flags & SESSION_WAIT_PRIVATE, &backing, &position);
    return backing.device == slot->backing.device && backing.inode == slot->backing.inode &&
        position == slot->position ? 0 : -ENOTSUP;
}

static void stop_session(ucontext_t *frame) {
    SessionCheckpoint *core = &linux_session->core;
    pthread_mutex_lock(&linux_session->gate);
    if (core->phase != SESSION_FREEZING) {
        pthread_mutex_unlock(&linux_session->gate);
        return;
    }
    const char *capture_detail = "register state";
    int error = linux_registers_capture(&thread->saved.registers, &thread->saved.xsave, frame, thread->guest_tls);
    if (!error) {
        capture_detail = "pending signals";
        sigset_t pending;
        uint64_t bits;
        if (sigpending(&pending)) error = -errno;
        else {
            memcpy(&bits, &pending, sizeof(bits));
            if (bits & ~(UINT64_C(1) << (SESSION_FREEZE_SIGNAL - 1))) error = -ENOTSUP;
        }
    }
    if (!error) {
        thread->saved.tid = thread->guest_tid;
        thread->saved.clear_tid = thread->clear_tid;
        memcpy(&thread->saved.mask, &frame->uc_sigmask, sizeof(thread->saved.mask));
    }
    int leader = thread->guest_tid == (uint32_t)getpid();
    if (error) {
        fprintf(stderr, "vmia: checkpoint guest %ld %s: %s\n", (long)getpid(), capture_detail, strerror(-error));
        session_checkpoint_abort(core, error);
    } else {
        (void)session_checkpoint_park(core);
    }
    pthread_cond_broadcast(&linux_session->changed);
    pthread_mutex_unlock(&process_lock);
    while (core->phase == SESSION_FREEZING) {
        error = linux_session_wait();
        if (error && core->phase == SESSION_FREEZING) {
            session_checkpoint_abort(core, error);
            pthread_cond_broadcast(&linux_session->changed);
        }
    }
    if (leader && core->phase == SESSION_CAPTURING) {
        pthread_mutex_unlock(&linux_session->gate);
        LinuxSessionThread records[LINUX_SESSION_THREADS];
        unsigned count = 1;
        const char *detail = "thread wait or process state";
        error = nondefault_signals || vmia_linux_files.vfs.next_ino != initial_vfs_ino ? -ENOTSUP : 0;
        if (!error) error = save_thread_wait(&records[0], thread);
        for (LinuxThread *member = active_threads; member && !error; member = member->active_next) {
            if (member == thread) continue;
            if (count == LINUX_SESSION_THREADS) { error = -E2BIG; break; }
            error = save_thread_wait(&records[count++], member);
        }
        if (!error) error = linux_session_save_worker(linux_session_worker, arena, &memory, records, count, &detail);
        if (error) fprintf(stderr, "vmia: checkpoint guest %ld %s: %s\n", (long)getpid(), detail, strerror(-error));
        pthread_mutex_lock(&linux_session->gate);
        session_checkpoint_report(core, error);
        pthread_cond_broadcast(&linux_session->changed);
    }
    while (core->phase == SESSION_CAPTURING || core->phase == SESSION_COMMITTED)
        pthread_cond_wait(&linux_session->changed, &linux_session->gate);
    pthread_mutex_unlock(&linux_session->gate);
    linux_xsave_clear(&thread->saved.xsave);
    pthread_mutex_lock(&process_lock);
}

static void set_frame_result(ucontext_t *frame, int64_t result) {
#if defined(__aarch64__)
    frame->uc_mcontext.regs[0] = (uint64_t)result;
#else
    frame->uc_mcontext.gregs[REG_RAX] = result;
#endif
}

static void resume_guest_frame(ucontext_t *frame) {
    if (thread->restore_record) {
        LinuxSessionThread *saved = thread->restore_record;
        thread->resume_error = linux_registers_resume(&saved->registers, &saved->xsave, frame);
        linux_xsave_clear(&saved->xsave);
        if (thread->resume_error) return;
        thread->guest_tls = saved->registers.tls;
        thread->guest_tid = saved->tid;
        thread->signal_mask = saved->mask;
        thread->clear_tid = saved->clear_tid;
        const LinuxSessionWait *wait = &saved->wait;
        if (memory.guest.prepare_access && wait->kind) {
            size_t length = wait->kind == SESSION_WAIT_PIPE_READ ? (size_t)wait->length : sizeof(uint32_t);
            pthread_mutex_lock(&process_lock);
            thread->resume_error = memory.guest.prepare_access(&memory.guest, wait->address, length);
            pthread_mutex_unlock(&process_lock);
            if (thread->resume_error) return;
        }
        int pipe = -1;
        if (wait->kind == SESSION_WAIT_PIPE_READ) {
            int fd = linux_session_pipe_reader(linux_session_find_description(wait->description));
            pipe = fd < 0 ? -1 : fcntl(fd, F_DUPFD_CLOEXEC, 3);
            if (pipe < 0) { thread->resume_error = fd < 0 ? -EINVAL : -errno; return; }
        }
        pthread_mutex_lock(&linux_session->gate);
        if (wait->kind == SESSION_WAIT_FUTEX) {
            LinuxSessionWaitSlot *slot = session_slot();
            slot->record = *wait;
            futex_key(wait->address, wait->flags & SESSION_WAIT_PRIVATE, &slot->backing, &slot->position);
        }
        session_checkpoint_report(&linux_session->core, 0);
        pthread_cond_broadcast(&linux_session->changed);
        while (linux_session->core.phase == SESSION_RESTORING)
            pthread_cond_wait(&linux_session->changed, &linux_session->gate);
        int committed = linux_session->core.phase == SESSION_COMMITTED;
        pthread_mutex_unlock(&linux_session->gate);
        if (!committed) _exit(125);
        thread->restore_record = NULL;
        if (wait->kind) {
            pthread_mutex_lock(&process_lock);
            int64_t result;
            if (pipe >= 0) {
                result = valid_memory(wait->address, (size_t)wait->length, GUEST_WRITE)
                    ? session_pipe_read(pipe, (void *)(uintptr_t)wait->address, (size_t)wait->length,
                                        1, &vmia_linux_block_hooks) : -EFAULT;
                close(pipe);
            } else {
                result = session_futex_wait(&vmia_linux_block_hooks);
            }
            set_frame_result(frame, result);
            pthread_mutex_unlock(&process_lock);
        }
    } else if (thread->clone_frame) {
        thread->resume_error = linux_registers_clone(frame, thread->clone_frame, thread->clone_stack);
        if (thread->resume_error) return;
        // The parent keeps its frame alive until this thread reports ready.
        thread->clone_frame = NULL;
        thread->guest_tls = thread->clone_tls;
        post_thread_gate(&thread->ready, gettid());
        (void)wait_thread_gate(&thread->release);
    } else {
        thread->resume_error = linux_registers_resume(&restored.registers, &restored.xsave, frame);
        linux_xsave_clear(&restored.xsave);
        if (thread->resume_error) return;
        thread->guest_tls = restored.registers.tls;
    }
    uint64_t mask = thread->signal_mask;
    if (memory.pager.pages) mask &= ~(UINT64_C(1) << (SIGSEGV - 1));
    memcpy(&frame->uc_sigmask, &mask, sizeof(mask));
}

static int request_resume(void) {
    const LinuxGuestRegisters *saved = thread->restore_record ? &thread->restore_record->registers :
        launch_mode->restore_input && !linux_session ? &restored.registers : NULL;
    linux_xsave_prepare_thread(saved, thread->clone_frame);
    sigset_t mask;
    sigfillset(&mask);
    sigdelset(&mask, SIGSYS);
    int error = pthread_sigmask(SIG_SETMASK, &mask, NULL);
    if (error) return -error;
    // The host signal frame belongs to this thread and installs its guest PC.
    thread->resume_pending = 1;
    if (syscall(SYS_tgkill, getpid(), gettid(), SIGSYS)) return -errno;
    return thread->resume_error ? thread->resume_error : -EIO;
}

static _Noreturn void exit_guest_thread(int status) {
    if (--live_threads == 0) _exit(status);
    if (tid_address(thread->clear_tid)) {
        uint32_t *address = (uint32_t *)(uintptr_t)thread->clear_tid;
        __atomic_store_n(address, 0, __ATOMIC_RELEASE);
        if (linux_session) session_futex_wake(thread->clear_tid, 0, UINT32_MAX, 1);
        else syscall(SYS_futex, address, FUTEX_WAKE, 1, NULL, NULL, 0);
    }
    LinuxThread **slot = &active_threads;
    while (*slot != thread) slot = &(*slot)->active_next;
    *slot = thread->active_next;
    if (source_session()) release_session_thread(thread->session_slot);
    thread->retired_next = retired_threads;
    retired_threads = thread;
    pthread_mutex_unlock(&process_lock);
    pthread_exit(NULL);
}

void vmia_linux_syscall_signal(int signal, siginfo_t *info, void *context) {
    ucontext_t *interrupted = context;
    if (signal == SIGSEGV) {
#if defined(__aarch64__)
        uint64_t pc = interrupted->uc_mcontext.pc;
        unsigned access = 0;
#else
        uint64_t pc = (uint64_t)interrupted->uc_mcontext.gregs[REG_RIP];
        uint64_t error = (uint64_t)interrupted->uc_mcontext.gregs[REG_ERR];
        unsigned access = error & 16 ? GUEST_EXEC : error & 2 ? GUEST_WRITE : GUEST_READ;
#endif
        if (info->si_code == SEGV_ACCERR && pc - arena < LINUX_GUEST_ARENA_SIZE) {
            uint64_t address = (uintptr_t)info->si_addr;
            int retry = thread->pager_fault_pc != pc || thread->pager_fault_address != address;
            pthread_mutex_lock(&process_lock);
            int result = guest_pager_fault(&memory.pager, address, access, retry);
            pthread_mutex_unlock(&process_lock);
            if (result > 0) {
                thread->pager_fault_pc = pc;
                thread->pager_fault_address = address;
                return;
            }
        }
        struct sigaction action = {.sa_handler = SIG_DFL};
        sigaction(SIGSEGV, &action, NULL);
        if (info->si_code <= 0) raise(SIGSEGV);
        return;
    }
    if (signal == SESSION_FREEZE_SIGNAL) {
#if defined(__aarch64__)
        uint64_t pc = interrupted->uc_mcontext.pc;
#else
        uint64_t pc = (uint64_t)interrupted->uc_mcontext.gregs[REG_RIP];
#endif
        if (source_session() && (pc >> 32) == (arena >> 32)) {
            pthread_mutex_lock(&process_lock);
            stop_session(interrupted);
            pthread_mutex_unlock(&process_lock);
        }
        return;
    }
    if (thread->resume_pending && info->si_code == SI_TKILL && info->si_pid == getpid()) {
        thread->resume_pending = 0;
        resume_guest_frame(context);
        return;
    }
    if (info->si_code <= 0) _exit(128 + SIGSYS);
    pthread_mutex_lock(&process_lock);
    reap_threads();
    thread->interrupted = interrupted;
    GuestSyscall call = {.number = (unsigned)info->si_syscall};
    if (call.number == VMIA_LINUX_CHECKPOINT_SYSCALL && launch_mode->checkpoint_output && !linux_session) {
        /* Linux reports the PC after the trapped syscall. The return value
         * is defined here before saving the architectural register state. */
#if defined(__aarch64__)
        interrupted->uc_mcontext.regs[0] = 0;
#else
        interrupted->uc_mcontext.gregs[REG_RAX] = 0;
#endif
        const char *unsupported;
        int error = checkpoint_guest(&unsupported);
        if (error) fprintf(stderr, "vmia: save checkpoint %s: %s%s\n", launch_mode->checkpoint_output,
                           unsupported ? "unsupported " : "", unsupported ? unsupported : strerror(-error));
        _exit(error ? 125 : 0);
    }
#if defined(__aarch64__)
    for (size_t i = 0; i < 6; ++i) call.args[i] = interrupted->uc_mcontext.regs[i];
#else
    greg_t *r = interrupted->uc_mcontext.gregs;
    call.args[0] = r[REG_RDI]; call.args[1] = r[REG_RSI]; call.args[2] = r[REG_RDX];
    call.args[3] = r[REG_R10]; call.args[4] = r[REG_R8];  call.args[5] = r[REG_R9];
#endif
    const GuestHost host = {.files = &vmia_linux_files.table, .rw = file_rw,
        .readv = read_vectors, .writev = write_vectors, .operation = guest_operation, .events = &linux_fd_events};
#if defined(__aarch64__)
    GuestSyscallResult result = linux_aarch64_syscall(&memory.guest, &host, &call);
#else
    GuestSyscallResult result = linux_x86_64_syscall(&memory.guest, &host, &call);
#endif
    set_frame_result(interrupted, result.value);
    if (result.exited) {
        if (launch_mode->checkpoint_output && !linux_session) {
            fputs("vmia: guest exited before reaching the checkpoint syscall\n", stderr);
            _exit(125);
        }
        if (linux_session && !launch_mode->restore_input && (call.number != SYS_exit || live_threads == 1)) {
            abort_session(-ECANCELED);
            if (!linux_session_worker) linux_session_discard();
        }
        if (call.number == SYS_exit) exit_guest_thread((int)result.value);
        _exit((int)result.value);
    }
    stop_if_freezing();
    thread->interrupted = NULL;
    pthread_mutex_unlock(&process_lock);
}

static int install_syscall_bridge(void) {
    LinuxThread *main_thread = allocate_thread();
    if (!main_thread) return -1;
    int error = attach_thread(main_thread);
    if (error) {
        munmap(main_thread, VMIA_LINUX_SIGNAL_STACK_SIZE);
        errno = -error;
        return -1;
    }
    main_thread->worker = pthread_self();
    active_threads = main_thread;
    struct sigaction action = {.sa_sigaction = vmia_linux_signal_entry, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigfillset(&action.sa_mask);
    if (sigaction(SIGSYS, &action, NULL)) return -1;
    if (memory.pager.pages && sigaction(SIGSEGV, &action, NULL)) return -1;
    if (source_session() && sigaction(SESSION_FREEZE_SIGNAL, &action, NULL)) return -1;
    sigset_t mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGSYS);
    if (source_session()) {
        sigaddset(&mask, SESSION_FREEZE_SIGNAL);
        sigaddset(&mask, SIGCHLD);
    }
    if (sigprocmask(SIG_UNBLOCK, &mask, NULL)) return -1;
    // The guest fits in one 4 GiB aligned span. Host calls and signal returns
    // keep their direct kernel path. This is an ABI bridge for trusted guests.
    struct sock_filter filter[] = {
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, instruction_pointer) + 4),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, (uint32_t)(arena >> 32), 0, 3),
        BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(struct seccomp_data, nr)),
        BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, SYS_rt_sigreturn, 1, 0),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_TRAP),
        BPF_STMT(BPF_RET | BPF_K, SECCOMP_RET_ALLOW),
    };
    struct sock_fprog program = {.len = sizeof(filter) / sizeof(*filter), .filter = filter};
    if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0)) return -1;
    return prctl(PR_SET_SECCOMP, SECCOMP_MODE_FILTER, &program);
}

static int resolve_program(const char *name, char *path) {
    LinuxFiles *fs = &vmia_linux_files;
    if (strchr(name, '/'))
        return linux_state_normalize_path(&fs->state, fs->tar, fs->cwd, name, LINUX_PATH_NORMAL, path, NULL);
    static const char *const directories[] = {"/usr/local/sbin", "/usr/local/bin", "/usr/sbin", "/usr/bin", "/sbin", "/bin"};
    for (size_t i = 0; i < sizeof(directories) / sizeof(*directories); ++i) {
        int n = snprintf(path, KERNEL_VFS_PATH_MAX, "%s/%s", directories[i], name);
        if (n < 0 || n >= KERNEL_VFS_PATH_MAX) return -ENAMETOOLONG;
        LinuxPath file;
        int error = linux_state_resolve(&fs->state, fs->tar, path, 0, &file);
        if (error && error != -ENOENT) return error;
        if (!error && S_ISREG(file.mode) && (file.mode & 0111)) return 0;
    }
    return -ENOENT;
}

static int restore_guest(void) {
    LinuxFiles *fs = &vmia_linux_files;
    const uint64_t reserved = (UINT64_C(1) << (SIGSYS - 1)) | (UINT64_C(1) << (SIGKILL - 1)) |
                              (UINT64_C(1) << (SIGSTOP - 1));
    if ((restored.signal_mask & reserved) || stdio_slots(&fs->table) != restored.stdio_mask ||
        strcmp(fs->state.path, restored.state_path)) return -EINVAL;
    strcpy(fs->cwd, restored.cwd);
    strcpy(fs->vfs.exe_path, restored.exe_path);
    memcpy(fs->vfs.cmdline, restored.cmdline, restored.cmdline_len);
    fs->vfs.cmdline_len = restored.cmdline_len;
    umask(restored.umask);

    if (install_syscall_bridge()) return -errno;
    thread->signal_mask = restored.signal_mask;
    return request_resume();
}

static _Noreturn void run_restored_worker(unsigned index) {
    const LinuxSessionHeader *h = &linux_session->header;
select_worker:
    linux_session_worker = index;
    const LinuxSessionWorker *worker = &h->worker[index];
    linux_session->host_pid[index] = getpid();
    const char *detail = "spawn worker";
    int error = 0;
    for (unsigned i = index + 1; i < h->workers; ++i) {
        if (h->worker[i].parent != worker->pid) continue;
        pid_t child = fork();
        if (!child) { index = i; goto select_worker; }
        if (child < 0) { error = -errno; break; }
    }
    LinuxSessionThread *records = NULL;
    if (!error && !(records = calloc(worker->threads, sizeof(*records)))) error = -ENOMEM;
    if (!error) error = linux_session_load_worker(index, &arena, &memory, records, &detail);
    linux_session_close_objects();
    linux_session_discard();
    if (!error) {
        detail = "enter worker";
        if (install_syscall_bridge()) error = -errno;
    }
    if (!error) {
        live_threads = worker->threads;
        thread->restore_record = &records[0];
        for (unsigned i = 1; i < worker->threads; ++i) {
            LinuxThread *child = allocate_thread();
            if (!child) { error = -errno; break; }
            child->restore_record = &records[i];
            child->session_slot = i;
            child->active_next = active_threads;
            active_threads = child;
            error = -pthread_create(&child->worker, NULL, start_thread, child);
            if (error) break;
        }
        if (!error) error = request_resume();
    }
    fprintf(stderr, "vmia: restore guest %u %s: %s\n", worker->pid, detail, strerror(-error));
    abort_session(error);
    _exit(125);
}

static int restore_session(void) {
    int error = linux_session_open_objects();
    if (!error && prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) error = -errno;
    if (error) {
        fprintf(stderr, "vmia: restore session resources: %s\n", strerror(-error));
        linux_session_close_objects();
        linux_session_discard();
        return 125;
    }
    pid_t worker = fork();
    if (!worker) {
        if (setpgid(0, 0)) {
            abort_session(-errno);
            _exit(125);
        }
        run_restored_worker(0);
    }
    if (worker > 0) (void)setpgid(worker, worker);
    else error = -errno;
    linux_session_close_objects();
    linux_session_discard();
    if (error) {
        fprintf(stderr, "vmia: create session worker: %s\n", strerror(-error));
        return 125;
    }
    pthread_mutex_lock(&linux_session->gate);
    SessionCheckpoint *core = &linux_session->core;
    while (core->phase == SESSION_RESTORING && core->reports < core->threads) {
        error = linux_session_wait();
        if (error && core->phase == SESSION_RESTORING && core->reports < core->threads)
            session_checkpoint_abort(core, error);
    }
    error = session_checkpoint_finish(core, 0);
    pthread_cond_broadcast(&linux_session->changed);
    pthread_mutex_unlock(&linux_session->gate);
    if (error) {
        fprintf(stderr, "vmia: restore session before guest entry: %s\n", strerror(-error));
        (void)kill(-worker, SIGKILL);
        while (waitpid(-worker, NULL, 0) >= 0 || errno == EINTR) {}
        return 125;
    }
    int status;
    pid_t exited;
    do exited = waitpid(worker, &status, 0); while (exited < 0 && errno == EINTR);
    if (atomic_load(&linux_session->page_error)) {
        (void)kill(-worker, SIGKILL);
        while (waitpid(-worker, NULL, 0) >= 0 || errno == EINTR) {}
        return 125;
    }
    return exited < 0 ? 125 : WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

static int source_supervisor(uint64_t entry, uint64_t sp) {
    if (prctl(PR_SET_CHILD_SUBREAPER, 1, 0, 0, 0)) return -errno;
    sigset_t signals, previous;
    sigemptyset(&signals);
    sigaddset(&signals, SESSION_FREEZE_SIGNAL);
    sigaddset(&signals, SIGCHLD);
    int error = pthread_sigmask(SIG_BLOCK, &signals, &previous);
    if (error) return -error;
    pid_t root = fork();
    if (!root) {
        pthread_mutex_lock(&linux_session->gate);
        linux_session->header.worker[0].pid = linux_session->host_pid[0] = getpid();
        pthread_mutex_unlock(&linux_session->gate);
        if (install_syscall_bridge()) _exit(125);
        pthread_mutex_lock(&linux_session->gate);
        session_slot()->host_tid = gettid();
        pthread_mutex_unlock(&linux_session->gate);
        vmia_linux_enter(entry, sp);
    }
    if (root < 0) {
        error = -errno;
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
        return error;
    }
    int status = 0;
    int saving = 0;
    struct timespec deadline = {0};
    for (;;) {
        const struct timespec delay = {.tv_nsec = SESSION_WAIT_POLL_MS * 1000000};
        int event = sigtimedwait(&signals, NULL, saving ? &delay : NULL);
        pid_t exited = waitpid(root, &status, WNOHANG);
        if (exited == root) break;
        if (exited < 0 && errno != EINTR) { status = 125 << 8; break; }
        SessionCheckpoint *core = &linux_session->core;
        pthread_mutex_lock(&linux_session->gate);
        if (event == SESSION_FREEZE_SIGNAL && !session_checkpoint_begin_freeze(core)) {
            clock_gettime(CLOCK_MONOTONIC, &deadline);
            deadline.tv_sec += 5;
            pthread_cond_broadcast(&linux_session->changed);
        }
        if (core->phase == SESSION_FREEZING) {
            struct timespec now;
            clock_gettime(CLOCK_MONOTONIC, &now);
            if (now.tv_sec > deadline.tv_sec ||
                (now.tv_sec == deadline.tv_sec && now.tv_nsec >= deadline.tv_nsec)) {
                fprintf(stderr, "vmia: freeze session: %u of %u threads reached a checkpoint boundary\n",
                        core->parked, core->threads);
                session_checkpoint_abort(core, -ETIMEDOUT);
                pthread_cond_broadcast(&linux_session->changed);
            } else {
                for (unsigned i = 0; i < core->workers; ++i)
                    for (unsigned j = 0; j < LINUX_SESSION_THREADS; ++j) {
                        int tid = linux_session->slots[i][j].host_tid;
                        if (tid > 0) (void)syscall(SYS_tgkill, linux_session->host_pid[i], tid, SESSION_FREEZE_SIGNAL);
                    }
            }
        }
        if (core->phase == SESSION_CAPTURING && core->reports == core->workers) {
            error = core->error ? core->error : linux_session_publish();
            session_checkpoint_finish(core, error);
            if (error) {
                fprintf(stderr, "vmia: save session checkpoint: %s\n", strerror(-error));
                pthread_cond_broadcast(&linux_session->changed);
            } else {
                // Keep the gate across teardown. Exiting a parked worker must
                // not kill another thread while it owns the shared gate.
                for (unsigned i = 0; i < core->workers; ++i)
                    (void)kill(linux_session->host_pid[i], SIGKILL);
                for (unsigned i = 0; i < core->workers; ++i)
                    while (waitpid(linux_session->host_pid[i], NULL, 0) < 0 && errno == EINTR) {}
                pthread_mutex_unlock(&linux_session->gate);
                return 0;
            }
        }
        // Workers can abort during freezing, before the publish path runs.
        if (core->phase == SESSION_ABORTED) linux_session_discard();
        saving = core->phase == SESSION_FREEZING || core->phase == SESSION_CAPTURING;
        pthread_mutex_unlock(&linux_session->gate);
    }
    linux_session_discard();
    return WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
}

int vmia_linux_run(const VmTar *tar, char **argv, const LinuxLaunch *launch) {
    long page = sysconf(_SC_PAGESIZE);
    if (page <= 0) return 125;
    launch_mode = launch;
    if (launch->session) {
        int error = linux_session_open(launch, machine, (size_t)page);
        if (error) {
            fprintf(stderr, "vmia: open session checkpoint: %s\n", strerror(-error));
            linux_session_discard();
            return 125;
        }
    }
    if (launch->restore_input && !launch->session) {
        int error = linux_checkpoint_load(launch->restore_input, machine, &launch->bundle,
                                          (size_t)page, launch->eager_restore, &arena, &memory, &restored);
        if (error) {
            fprintf(stderr, "vmia: read checkpoint %s: %s\n", launch->restore_input, strerror(-error));
            return 125;
        }
    } else if (!launch->restore_input) {
        memory.guest.page_size = (size_t)page;
        arena = linux_memory_reserve();
        if (!arena) {
            fprintf(stderr, "vmia: reserve guest address space: %s\n", strerror(errno));
            return 125;
        }
    }
    if (setenv("ELFRUN_FAKEROOT", "1", 1)) {
        if (launch->session) linux_session_discard();
        return 125;
    }
    int error = linux_files_init(tar, machine, &memory.guest, random_bytes, pid, ppid);
    if (error) {
        fprintf(stderr, "vmia: prepare persistent paths: %s\n", strerror(-error));
        if (launch->session) linux_session_discard();
        return 125;
    }
    if (launch->session) {
        if (launch->restore_input) return restore_session();
        vmia_linux_files.table.new_description_id = linux_session_fd_id;
        for (int fd = 0; fd < 3; ++fd) {
            GuestFileDescription *file = guest_fd_file(&vmia_linux_files.table, fd);
            if (file) guest_file_set_id(file, (uint64_t)fd + 1);
        }
    }
    if (launch->restore_input) {
        error = restore_guest();
        fprintf(stderr, "vmia: resume checkpoint %s: %s\n", launch->restore_input, strerror(-error));
        return 125;
    }
    if (launch->checkpoint_output) {
        const GuestFdTable *files = &vmia_linux_files.table;
        for (int fd = 0; fd < 3; ++fd) {
            initial_stdio[fd] = guest_fd_acquire(files, fd);
            if (initial_stdio[fd]) initial_stdio_flags[fd] = fcntl(linux_native_fd(guest_fd_get(files, fd)), F_GETFL);
        }
        initial_vfs_ino = vmia_linux_files.vfs.next_ino;
    }
    char path[KERNEL_VFS_PATH_MAX];
    error = resolve_program(argv[0], path);
    if (!error) {
        char *environment[] = {"HOME=/root", "USER=root", "LOGNAME=root", "SHELL=/bin/sh",
            "PATH=/usr/local/sbin:/usr/local/bin:/usr/sbin:/usr/bin:/sbin:/bin", NULL, NULL, NULL};
        char terminal[128];
        char timezone[VMIA_TIMEZONE_SIZE + sizeof("TZ=")];
        size_t envc = 5;
        int configured_timezone = guest_timezone_environment(timezone);
        if (configured_timezone < 0) {
            fputs("vmia: VMIA_TZ is too long\n", stderr);
            return 125;
        }
        if (configured_timezone) environment[envc++] = timezone;
        const char *term = getenv("TERM");
        if (term && strlen(term) < sizeof(terminal) - sizeof("TERM=")) {
            snprintf(terminal, sizeof(terminal), "TERM=%s", term);
            environment[envc++] = terminal;
        }
        size_t argc = 0;
        while (argv[argc]) ++argc;
        GuestAddress entry, sp;
        error = start_image(path, argc, argv, envc, environment, &entry, &sp);
        if (!error) {
            if (source_session()) {
                int result = source_supervisor(entry.value, sp.value);
                if (result >= 0) return result;
                fprintf(stderr, "vmia: start checkpoint supervisor: %s\n", strerror(-result));
                linux_session_discard();
                return 125;
            }
            if (install_syscall_bridge()) {
                fprintf(stderr, "vmia: set up Linux syscall dispatch: %s\n", strerror(errno));
                if (launch->session) linux_session_discard();
                return 125;
            }
            vmia_linux_enter(entry.value, sp.value);
        }
    }
    if (launch->session) linux_session_discard();
    fprintf(stderr, "vmia: %s: %s\n", argv[0], strerror(-error));
    return error == -ENOENT ? 127 : 126;
}
