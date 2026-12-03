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
// Each guest thread is a host thread, and fork is the host's fork: guest pids and tids are host
// ones, and a child process is a copy of this worker. A vfork child runs in its parent's worker
// until it calls execve or exits (start_vfork). execve replaces the guest program in this
// worker (linux/program.h). Not implemented yet: guest signal delivery (a guest fault ends the process with that signal; kill forwards a signal to the
// host only where the guest left its default action).

#include "engine.h"
#include "memory.h"
#include "program.h"
#include "../core/abi_wire.h"
#include "../core/errno_map.h"
#include "../core/guest.h"
#include "../core/sys_file.h"
#include "../core/sys_task.h"
#include "../core/task.h"
#include "../core/vdso.h"
#include "../core/vfs.h"
#include "../host/posix/dir_fs.h"
#include "../host/posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <linux/futex.h>
#include <sched.h>
#include <semaphore.h>
#include <setjmp.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/auxv.h>
#include <sys/mman.h>
#include <sys/random.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

extern char **environ;

enum {
    STACK_BYTES = 8 << 20,
    DISPATCH_STACK_BYTES = 1 << 20, // where engine code and the kernel layer run, per thread
    HOST_THREAD_STACK_BYTES = DISPATCH_STACK_BYTES + (256 << 10),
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

// A guest thread and the host thread that runs it. `guest` is first: the engines know only it;
// the kernel knows only `task`.
typedef struct {
    LinuxGuestThread guest;
    KernelTask task;
    jmp_buf exit; // where the host thread goes when the guest thread ends (run_thread)
} WorkerThread;

static struct {
    const LinuxEngine *engine;
    KernelProcess process;
    LinuxAddressSpace space;
    GuestFdTable files;
    KernelFiles kernel_files;
    KernelVfs vfs;
    DirFs root;    // the guest's root file system
    DirFs devices; // the host's /dev, below the kernel's devices
    KernelMount host_devices;
    pthread_mutex_t lock;
    WorkerThread main_thread;
    unsigned live_threads; // the process ends when the last one does
    struct VforkParent *vfork; // set while a vfork child runs in this process (start_vfork)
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

static WorkerThread *worker_thread(LinuxGuestThread *thread) { return (WorkerThread *)thread; }

static WorkerThread *task_thread(KernelTask *task) {
    return (WorkerThread *)((char *)task - offsetof(WorkerThread, task));
}

// ---- Threads and processes ----------------------------------------------------------------------

// What a new host thread reports to the clone that created it, before it runs guest code.
typedef struct {
    WorkerThread *thread;
    sem_t reported;
    int error;
    uint32_t tid;
} ThreadStart;

static void run_thread(WorkerThread *thread, const LinuxProgram *program, ThreadStart *start);

static void *thread_main(void *argument) {
    ThreadStart *start = argument;
    WorkerThread *thread = start->thread;
    thread->guest.tid = (uint32_t)gettid();
    run_thread(thread, NULL, start);
    free(thread);
    return NULL;
}

// A thread of this process (GUEST_CLONE_THREAD, with KernelCloneArgs): a host thread that starts
// in a copy of the caller's guest state. It waits for the process lock, which the caller holds
// until its clone call is done, before it runs guest code.
static int64_t clone_thread(LinuxGuestThread *parent, const uint64_t args[6]) {
    KernelCloneArgs request = {args[0], args[1], args[2], args[3], args[4]};
    if ((request.flags & KERNEL_CLONE_SETTLS) && request.tls >= worker.space.high) return -LINUX_EPERM;
    WorkerThread *child = calloc(1, sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    child->guest.guest_fs = request.flags & KERNEL_CLONE_SETTLS ? request.tls : parent->guest_fs;
    child->guest.signal_mask = parent->signal_mask;
    child->task = (KernelTask){.process = &worker.process};
    if (request.flags & KERNEL_CLONE_CHILD_CLEARTID)
        child->guest.clear_child_tid = (uint32_t *)(uintptr_t)request.child_tid;
    int error = worker.engine->clone(parent, &child->guest, request.stack);
    if (error) {
        free(child);
        return error;
    }
    ThreadStart start = {.thread = child};
    pthread_attr_t attributes;
    pthread_t host;
    if (sem_init(&start.reported, 0, 0)) error = -LINUX_EAGAIN;
    else if (pthread_attr_init(&attributes)) error = -LINUX_EAGAIN;
    else {
        pthread_attr_setstacksize(&attributes, HOST_THREAD_STACK_BYTES);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&host, &attributes, thread_main, &start)) error = -LINUX_EAGAIN;
        pthread_attr_destroy(&attributes);
    }
    if (error) {
        worker.engine->detach(&child->guest);
        free(child);
        return error;
    }
    while (sem_wait(&start.reported) && errno == EINTR) {}
    sem_destroy(&start.reported);
    if (start.error) return start.error; // the thread released itself
    ++worker.live_threads;
    return start.tid;
}

// The calling guest thread ends. The last thread to end ends the process.
static _Noreturn void exit_thread(LinuxGuestThread *thread, int status) {
    pthread_mutex_lock(&worker.lock);
    if (worker.live_threads == 1) _exit(status);
    --worker.live_threads;
    // CLONE_CHILD_CLEARTID: what pthread_join waits on, woken as Linux does (a shared futex).
    uint32_t *tid = thread->clear_child_tid;
    if (tid && writable((uintptr_t)tid, sizeof(*tid))) {
        __atomic_store_n(tid, 0, __ATOMIC_RELEASE);
        syscall(SYS_futex, tid, FUTEX_WAKE, 1, NULL, NULL, 0);
    }
    pthread_mutex_unlock(&worker.lock);
    longjmp(worker_thread(thread)->exit, 1);
}

// fork in the host, with the worker's own output flushed first so that it is not written twice.
static pid_t fork_host(void) {
    fflush(NULL);
    return fork();
}

// A process started with vfork (CLONE_VM and CLONE_VFORK) runs first inside this one, on the
// calling thread and in the same memory, while its parent waits, as on Linux: what it writes
// before execve, such as posix_spawn's error, is the parent's to see. What the parent must find
// as it left it is kept here. When the child calls execve or exits, the host forks; the new host
// process goes on as the child, and this one becomes the parent again, its clone returning the
// child's pid (finish_vfork). Until then the child sees its parent's pid.
typedef struct VforkParent {
    struct VforkParent *outer; // the parent was itself a vfork child
    LinuxGuestThread saved;    // the parent's guest state, as clone made it for a child
    uint64_t guest_fs, signal_mask;
    uint32_t *clear_child_tid;
    GuestFdTable files;
    char cwd[KERNEL_PATH_MAX];
    uint32_t umask;
    GuestSigaction actions[SIGNAL_COUNT];
} VforkParent;

static int64_t start_vfork(LinuxGuestThread *thread, const KernelCloneArgs *request) {
    VforkParent *parent = calloc(1, sizeof(*parent));
    if (!parent) return -LINUX_ENOMEM;
    parent->saved.guest_fs = thread->guest_fs;
    int error = worker.engine->clone(thread, &parent->saved, 0);
    if (error) {
        free(parent);
        return error;
    }
    parent->guest_fs = thread->guest_fs;
    parent->signal_mask = thread->signal_mask;
    parent->clear_child_tid = thread->clear_child_tid;
    guest_fd_table_copy(&worker.files, &parent->files);
    strcpy(parent->cwd, worker.kernel_files.cwd.path);
    parent->umask = worker.kernel_files.umask;
    memcpy(parent->actions, worker.actions, sizeof(parent->actions));
    parent->outer = worker.vfork;
    worker.vfork = parent;
    if (request->flags & KERNEL_CLONE_SETTLS) thread->guest_fs = request->tls;
    thread->clear_child_tid = request->flags & KERNEL_CLONE_CHILD_CLEARTID ?
        (uint32_t *)(uintptr_t)request->child_tid : NULL;
    if (request->stack) worker.engine->set_stack(thread, request->stack);
    return 0;
}

// The vfork child became process `pid` (or failed to, a negative errno): the calling thread is its
// parent again, and the parent's clone returns `pid`.
static int64_t finish_vfork(LinuxGuestThread *thread, int64_t pid) {
    VforkParent *parent = worker.vfork;
    worker.vfork = parent->outer;
    guest_fd_table_restore(&worker.files, &parent->files);
    if (strcmp(worker.kernel_files.cwd.path, parent->cwd)) kernel_files_chdir(&worker.kernel_files, parent->cwd);
    worker.kernel_files.umask = parent->umask;
    memcpy(worker.actions, parent->actions, sizeof(worker.actions));
    thread->guest_fs = parent->guest_fs;
    thread->signal_mask = parent->signal_mask;
    thread->clear_child_tid = parent->clear_child_tid;
    worker.engine->restore(thread, &parent->saved);
    free(parent);
    return pid;
}

// In a new host process: the vfork parents waiting in the old one are not this process's.
static void forget_vfork_parents(void) {
    while (worker.vfork) {
        VforkParent *parent = worker.vfork;
        worker.vfork = parent->outer;
        guest_fd_table_close_all(&parent->files);
        worker.engine->detach(&parent->saved);
        free(parent);
    }
}

// The calling thread is now the only one of a new host process.
static void become_child_process(LinuxGuestThread *thread) {
    thread->tid = (uint32_t)gettid();
    worker.live_threads = 1;
    forget_vfork_parents();
}

// A new process (GUEST_FORK, with KernelCloneArgs): with CLONE_VM, a vfork child (start_vfork);
// otherwise a host fork of this worker, in which the calling thread is the only one and continues
// on `stack` when one is given.
static int64_t fork_process(LinuxGuestThread *thread, const uint64_t args[6]) {
    KernelCloneArgs request = {args[0], args[1], args[2], args[3], args[4]};
    if ((request.flags & KERNEL_CLONE_SETTLS) && request.tls >= worker.space.high) return -LINUX_EPERM;
    if (request.flags & KERNEL_CLONE_VM) return start_vfork(thread, &request);
    pid_t pid = fork_host();
    if (pid < 0) return -errno;
    if (pid) return pid;
    become_child_process(thread);
    if (request.flags & KERNEL_CLONE_SETTLS) thread->guest_fs = request.tls;
    thread->clear_child_tid = request.flags & KERNEL_CLONE_CHILD_CLEARTID ?
        (uint32_t *)(uintptr_t)request.child_tid : NULL;
    if (request.stack) worker.engine->set_stack(thread, request.stack);
    return 0;
}

// The guest's dispositions on execve: handled signals go back to their default action, ignored
// ones stay ignored (the mask is the thread's and stays too).
static void reset_signal_actions(void) {
    for (size_t i = 0; i < SIGNAL_COUNT; ++i)
        if (worker.actions[i].handler != (uint64_t)(uintptr_t)SIG_IGN) worker.actions[i] = (GuestSigaction){0};
}

// Ends the process as Linux does when execve fails after the old program is gone.
static _Noreturn void die_by_signal(int signal_number) {
    signal(signal_number, SIG_DFL);
    sigset_t set;
    sigemptyset(&set);
    sigaddset(&set, signal_number);
    pthread_sigmask(SIG_UNBLOCK, &set, NULL);
    raise(signal_number);
    _exit(128 + signal_number);
}

// The program prepared, once it replaced the old one: valid until it starts.
static LinuxPreparedProgram current_program;

// What /proc shows of the program now running.
static void set_process_info(void) {
    KernelExec *exec = &current_program.exec;
    kernel_vfs_set_process_info(&worker.vfs, exec->program, exec->argc, exec->argv);
    kernel_vfs_set_executable(&worker.vfs, exec->file);
}

// execve (GUEST_EXECVE: path, argv, envp). Everything that can fail is checked before the old
// program is unmapped; after that, the new program starts on this thread and the call does not
// return.
static int64_t exec_program(LinuxGuestThread *thread, const uint64_t args[6]) {
    // Linux ends the other threads first; this worker cannot stop a host thread in the middle of
    // a host call yet (90-known-defects.md). A vfork child is alone in the process it becomes.
    if (worker.live_threads > 1 && !worker.vfork) return -LINUX_ENOSYS;
    LinuxPreparedProgram prepared = {0};
    int error = kernel_exec_copy(&worker.kernel_files, memory(), args[0], args[1], args[2], &prepared.exec);
    if (!error) error = linux_program_prepare(&worker.kernel_files, &prepared);
    if (!error && worker.vfork) {
        // The vfork child becomes a process of its own, which runs the new program.
        pid_t pid = fork_host();
        if (pid < 0) error = -errno;
        else if (pid) {
            linux_program_release(&prepared);
            return finish_vfork(thread, pid);
        } else {
            become_child_process(thread);
        }
    }
    if (error) {
        linux_program_release(&prepared);
        return error;
    }

    linux_memory_reset(&worker.space);
    guest_fd_close_on_exec(&worker.files);
    reset_signal_actions();
    thread->guest_fs = 0;
    thread->clear_child_tid = NULL;
    linux_program_release(&current_program);
    current_program = prepared;
    LinuxProgram program;
    if (linux_program_install(&worker.space, &current_program, &program)) die_by_signal(SIGSEGV);
    set_process_info();
    pthread_mutex_unlock(&worker.lock);
    worker.engine->enter(thread, &program);
    abort(); // enter does not return
}

// kill, tkill and tgkill (GUEST_KILL: target, signal, kind, thread group). Signals are not
// delivered to guest code yet: one the guest handles or ignores in this process is dropped, any
// other goes to the host, whose default action is Linux's.
static int64_t send_signal(const uint64_t args[6]) {
    enum { KILL, TKILL, TGKILL };
    int target = (int)args[0], signal_number = (int)args[1];
    if (signal_number < 0 || signal_number > SIGNAL_COUNT) return -LINUX_EINVAL;
    int own = args[2] == KILL ? target == getpid() || target == 0 : args[2] == TKILL || (int)args[3] == getpid();
    if (own && signal_number && worker.actions[signal_number - 1].handler) return 0;
    long result = args[2] == KILL ? kill(target, signal_number) :
                  args[2] == TKILL ? syscall(SYS_tkill, target, signal_number) :
                  syscall(SYS_tgkill, (int)args[3], target, signal_number);
    return host_result(result);
}

static int64_t operation(KernelTask *task, GuestOperation op, const uint64_t args[6]) {
    LinuxGuestThread *thread = &task_thread(task)->guest;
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
    case GUEST_CLONE_THREAD: return clone_thread(thread, args);
    case GUEST_FORK: return fork_process(thread, args);
    case GUEST_EXECVE: return exec_program(thread, args);
    case GUEST_WAIT: return blocking_syscall(SYS_wait4, args);
    case GUEST_KILL: return send_signal(args);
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

static int64_t poll_files(GuestPollFd *fds, size_t count, int64_t *remaining_ns) {
    return host_files_poll(&worker.files, fds, count, remaining_ns, &block_hooks);
}

static const GuestFdEventOps events = {.poll = poll_files};

static const GuestHost host = {
    .files = &worker.files,
    .events = &events,
    .kernel_files = &worker.kernel_files,
    .operation = operation,
};

static int64_t handle_syscall(LinuxGuestThread *thread, const GuestSyscall *call) {
    pthread_mutex_lock(&worker.lock);
    GuestSyscallResult result = linux_x86_64_syscall(&worker_thread(thread)->task, &host, call);
    if (result.exited && worker.vfork) {
        // A vfork child that exits becomes a process only to end with its status.
        pid_t pid = fork_host();
        if (!pid) _exit((int)result.value);
        result = (GuestSyscallResult){.value = finish_vfork(thread, pid < 0 ? -errno : pid)};
    }
    pthread_mutex_unlock(&worker.lock);
    if (result.exited == GUEST_EXIT_PROCESS) _exit((int)result.value);
    if (result.exited == GUEST_EXIT_THREAD) exit_thread(thread, (int)result.value);
    return result.value;
}

// The host thread's part in running a guest thread, on a dispatch stack inside its own stack, so
// that exit_thread's longjmp goes back up the same stack. `program` starts a process; without one
// the thread continues where clone left it, once its creator's clone call is done.
static __attribute__((noinline)) _Noreturn void run_on_dispatch_stack(WorkerThread *thread,
                                                                      const LinuxProgram *program,
                                                                      ThreadStart *start) {
    _Alignas(16) unsigned char dispatch[DISPATCH_STACK_BYTES];
    int error = worker.engine->attach(&thread->guest, dispatch + sizeof(dispatch));
    if (start) {
        start->error = error;
        start->tid = thread->guest.tid;
        sem_post(&start->reported); // `start` belongs to the creator from here on
    }
    if (error) {
        if (program) fail("cannot start the guest thread");
        longjmp(thread->exit, 1);
    }
    if (program) worker.engine->enter(&thread->guest, program);
    pthread_mutex_lock(&worker.lock);
    pthread_mutex_unlock(&worker.lock);
    worker.engine->resume(&thread->guest);
    abort(); // enter and resume do not return
}

// Runs `thread` on this host thread until the guest thread ends.
static void run_thread(WorkerThread *thread, const LinuxProgram *program, ThreadStart *start) {
    if (!setjmp(thread->exit)) run_on_dispatch_stack(thread, program, start);
    worker.engine->detach(&thread->guest);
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
static const LinuxEngine *select_engine(const LinuxEngineConfig *config) {
    const char *wanted = getenv("ELFRUN_ENGINE");
    if (!wanted || !*wanted) wanted = linux_aot_engine.name;
    const LinuxEngine *engines[] = {&linux_shadow_engine, &linux_aot_engine};
    for (size_t i = 0; i < sizeof(engines) / sizeof(engines[0]); ++i) {
        const LinuxEngine *engine = engines[i];
        if (strcmp(wanted, engine->name)) continue;
        const char *error = engine->init(config);
        if (error) fail(error);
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
    worker.process = (KernelProcess){.machine = GUEST_X86_64, .memory = &worker.space.memory};
    if ((size_t)sysconf(_SC_PAGESIZE) != memory()->page_size) fail("the host page size is not 4 KiB");

    // Setting up the process takes the process lock, as system calls do: opening files can drop it.
    pthread_mutex_lock(&worker.lock);
    guest_fd_table_init(&worker.files);
    mount_file_systems();
    install_standard_streams();

    LinuxEngineConfig config = {
        .handler = handle_syscall,
        .space = &worker.space,
    };
    const char *message = x86_insn_policy_parse(getenv("ELFRUN_INSN_POLICY"), &config.insn_policy);
    if (message) fail(message);
    size_t envc = 0;
    while (environ[envc]) ++envc;
    int error = kernel_exec_open(&worker.kernel_files, argv[1], (size_t)argc - 1, argv + 1, envc, environ,
                                 &current_program.exec);
    if (!error) error = linux_program_prepare(&worker.kernel_files, &current_program);
    if (error) {
        fprintf(stderr, "elfrun-linux: cannot run %s: %s\n", argv[1], strerror(-error));
        _exit(EXIT_WORKER_FAILURE);
    }
    LinuxProgram program;
    if ((error = linux_program_install(&worker.space, &current_program, &program))) {
        fprintf(stderr, "elfrun-linux: cannot load %s: %s\n", argv[1], strerror(-error));
        _exit(EXIT_WORKER_FAILURE);
    }
    set_process_info();
    worker.engine = select_engine(&config);
    worker.main_thread.guest.tid = (uint32_t)gettid();
    worker.main_thread.task = (KernelTask){.process = &worker.process};
    worker.live_threads = 1;
    pthread_mutex_unlock(&worker.lock);

    run_thread(&worker.main_thread, &program, NULL);
    // The main thread ended and others go on: the process ends with the last of them.
    pthread_exit(NULL);
}
