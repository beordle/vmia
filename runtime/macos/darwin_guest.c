// The macOS worker's guest process (darwin_guest.h): its signals, threads, memory and processes.
//
// Its files are on the mount table (core/fs.h), and core/ answers their system calls
// (core/sys_file.h): the launcher's host directories are proxy file systems (proxy_fs.h), the
// kernel's /proc, /dev and /sys are mounted over them, and the host's files are guest open files
// (darwin_file.h).

#include "darwin_guest.h"
#include "darwin_file.h"
#include "fd_events.h"
#include "guest_code.h"
#include "guest_futex.h"
#include "guest_jit.h"
#include "instance_jobs.h"
#include "proxy_fs.h"
#include "unix_message.h"
#include "../abi/guest_abi.h"
#include "../core/errno_map.h"
#include "../core/exec_hooks.h"
#include "../core/futex.h"
#include "../core/host_sync.h"
#include "../core/mm.h"
#include "../core/signalfd.h"
#include "../core/sys_signal.h"
#include "../core/socket.h"
#include "../core/sysvipc.h"
#include "../core/vfs.h"

#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sched.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    LINUX_O_NONBLOCK = KOPEN_NONBLOCK, LINUX_O_CLOEXEC = KOPEN_CLOEXEC,
    LINUX_MAP_NORESERVE = 0x4000, LINUX_MAP_STACK = 0x20000,
};

static KernelProcess process;

// What the macOS worker still keeps for the process itself; moves into `process` as its system
// calls move into core/ (refactor/02-context.md, 2.2).
static struct {
    GuestMemory *memory;
    GuestFdTable files;
    KernelFiles kernel_files;
    ProxyFs mounts[ROOTFS_MOUNT_COUNT];
    KernelMount devices; // the lower layer of the kernel's /dev (darwin_devices_ops)
    int broker;
    int in_instance;
    uint64_t brk;
    uint64_t image_base;
    size_t image_size;
    DarwinGuestExec exec;
    pthread_mutex_t *lock;
    uint64_t rlimits[16][2];
    uint64_t cap_effective, cap_permitted, cap_inheritable;
    pid_t initial_pid;
} task;
static GuestSockets sockets;
static KernelVfs vfs;

// Darwin's signal of each Linux signal below the real-time ones; SIGSTKFLT and SIGPWR have none.
static const int darwin_signals[32] = {
    0, SIGHUP, SIGINT, SIGQUIT, SIGILL, SIGTRAP, SIGABRT, SIGBUS, SIGFPE, SIGKILL, SIGUSR1, SIGSEGV,
    SIGUSR2, SIGPIPE, SIGALRM, SIGTERM, 0, SIGCHLD, SIGCONT, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGURG,
    SIGXCPU, SIGXFSZ, SIGVTALRM, SIGPROF, SIGWINCH, SIGIO, 0, SIGSYS,
};

int darwin_linux_to_darwin_sig(int lsig) {
    return lsig > 0 && lsig < 32 ? darwin_signals[lsig] : 0;
}

int darwin_darwin_to_linux_sig(int dsig) {
    for (int lsig = 1; dsig > 0 && lsig < 32; ++lsig)
        if (darwin_signals[lsig] == dsig) return lsig;
    return 0; // SIGEMT and SIGINFO
}

static int darwin_vfs_random(void *buf, size_t len) {
    arc4random_buf(buf, len);
    return 0;
}

static int64_t darwin_vfs_pid(void) { return (int64_t)getpid(); }
static int64_t darwin_vfs_ppid(void) {
    return getpid() == task.initial_pid ? 1 : (int64_t)getppid();
}

static void unlock_sockets(void) {
    exec_host_block();
    pthread_mutex_unlock(task.lock);
}
static void lock_sockets(void) {
    pthread_mutex_lock(task.lock);
    exec_host_unblock();
}
static void darwin_block_unlock(void *ctx) {
    (void)ctx;
    unlock_sockets();
}
static void darwin_block_lock(void *ctx) {
    (void)ctx;
    lock_sockets();
}
static const KernelBlockHooks darwin_io_hooks = {
    .unlock_before_sleep = darwin_block_unlock,
    .lock_after_sleep = darwin_block_lock,
    .ctx = NULL,
};

int darwin_linux_errno(int error) {
    return linux_errno_from_posix(error);
}

KernelProcess *darwin_guest_process(void) { return &process; }

// ---- Signals (core/host.h) ----------------------------------------------------------------------
//
// The host catches every signal the guest does not ignore (route_signal), and its handler posts
// it to the kernel (kernel_signal_post), which carries out default actions as signals arrive and
// keeps the rest pending until a thread takes them: where a system call ends
// (kernel_syscall_exit), or where the engine stops guest code for them (DarwinSignalEngine). A
// signal handler can do no more than post, so a relay thread does the rest after every signal
// posted: the signalfds look again, and the threads that can take a signal leave their waits
// (darwin_guest_kick). Signals the guest sends its own process and threads go straight to the
// kernel; other processes get them through Darwin's kill, which has no real-time signals.

// libsystem_kernel's futex, which a signal handler may wake. The timeout is in nanoseconds, 0 for
// none.
enum { UL_COMPARE_AND_WAIT = 1, ULF_WAKE_ALL = 0x100 };
extern int __ulock_wait2(uint32_t operation, void *address, uint64_t value, uint64_t timeout_ns, uint64_t value2);
extern int __ulock_wake(uint32_t operation, void *address, uint64_t wake_value);

enum { FAULT_SIGNALS = 1u << (SIGSEGV - 1) | 1u << (SIGBUS - 1) | 1u << (SIGILL - 1) | 1u << (SIGTRAP - 1) };

static const DarwinSignalEngine *signal_engine;
// The live threads. Changes take the process lock and threads_lock, so that either is enough to
// read them: the process lock for system calls, threads_lock for the relay, which never takes
// the process lock (a fork child's may be a copy still held).
static DarwinGuestThread *threads;
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
static _Thread_local DarwinGuestThread *current_thread;

void darwin_guest_thread_attach(DarwinGuestThread *thread, pthread_t host) {
    thread->host = host;
    atomic_store_explicit(&thread->kicked, 0, memory_order_relaxed);
    pthread_mutex_lock(&threads_lock);
    thread->next = threads;
    threads = thread;
    pthread_mutex_unlock(&threads_lock);
}

void darwin_guest_thread_detach(DarwinGuestThread *thread) {
    pthread_mutex_lock(&threads_lock);
    for (DarwinGuestThread **link = &threads; *link; link = &(*link)->next)
        if (*link == thread) {
            *link = thread->next;
            break;
        }
    pthread_mutex_unlock(&threads_lock);
    if (current_thread == thread) current_thread = NULL;
}

void darwin_guest_thread_enter(DarwinGuestThread *thread) {
    current_thread = thread;
    sigset_t none;
    sigemptyset(&none);
    pthread_sigmask(SIG_SETMASK, &none, NULL);
}

DarwinGuestThread *darwin_guest_thread_current(void) { return current_thread; }

DarwinGuestThread *darwin_guest_thread_find(int32_t tid) {
    for (DarwinGuestThread *thread = threads; thread; thread = thread->next)
        if (thread->tid == tid) return thread;
    return NULL;
}

void darwin_guest_kick(DarwinGuestThread *thread) {
    darwin_futex_interrupt_tid((uint32_t)thread->tid);
    if (!atomic_exchange_explicit(&thread->kicked, 1, memory_order_acq_rel)) pthread_kill(thread->host, SIGURG);
}

static uint32_t engine_signals(void) {
    return FAULT_SIGNALS | (signal_engine ? signal_engine->host_signals : 0);
}

// What the guest's handler gets for a Darwin signal: its number, who sent it and how.
static LinuxSignalfdSiginfo guest_siginfo(int host, const siginfo_t *info) {
    enum { LINUX_SI_QUEUE = -1, LINUX_SI_KERNEL = 0x80, LINUX_SIGCHLD = 17 };
    int signal = darwin_darwin_to_linux_sig(host);
    LinuxSignalfdSiginfo record = {.ssi_signo = (uint32_t)signal, .ssi_errno = info->si_errno,
                                   .ssi_pid = (uint32_t)info->si_pid, .ssi_uid = info->si_uid};
    if (info->si_code == SI_QUEUE) {
        record.ssi_code = LINUX_SI_QUEUE;
        record.ssi_ptr = (uint64_t)(uintptr_t)info->si_value.sival_ptr;
        record.ssi_int = info->si_value.sival_int;
    } else if (info->si_code >= SI_USER) { // kill, and Darwin's other codes from a process
        record.ssi_code = LINUX_SI_USER;
    } else if (signal == LINUX_SIGCHLD && info->si_code > 0) { // CLD_*, which Linux numbers alike
        record.ssi_code = info->si_code;
        record.ssi_status = info->si_code == CLD_EXITED ? info->si_status : darwin_darwin_to_linux_sig(info->si_status);
    } else {
        record.ssi_code = LINUX_SI_KERNEL;
    }
    return record;
}

// The host's handler for the signals the guest catches: posts them to the kernel, for the thread
// it interrupted (or the process, on a thread that runs no guest thread), and lets the engine
// stop guest code for them. A SIGURG the worker sent is only a kick.
static void catch_signal(int host, siginfo_t *info, void *context) {
    int saved_errno = errno;
    DarwinGuestThread *thread = current_thread;
    if (host != SIGURG || !thread || !atomic_exchange_explicit(&thread->kicked, 0, memory_order_acq_rel)) {
        LinuxSignalfdSiginfo record = guest_siginfo(host, info);
        kernel_signal_post(&process, thread ? &thread->task : NULL, HOST_SIGNAL_PROCESS, &record);
    }
    if (thread && signal_engine && signal_engine->interrupt) signal_engine->interrupt(context);
    errno = saved_errno;
}

static int wait_signal(KernelProcess *waiting, uint32_t seen, int64_t *timeout_ns) {
    if (timeout_ns && *timeout_ns <= 0) return -LINUX_ETIMEDOUT;
    int64_t start = kernel_clock_monotonic_ns();
    exec_host_block();
    pthread_mutex_unlock(task.lock);
    int result = __ulock_wait2(UL_COMPARE_AND_WAIT, &waiting->signal_events, seen,
                               timeout_ns ? (uint64_t)*timeout_ns : 0, 0);
    int error = errno;
    pthread_mutex_lock(task.lock);
    exec_host_unblock();
    if (timeout_ns) *timeout_ns -= kernel_clock_monotonic_ns() - start;
    return result < 0 && error == ETIMEDOUT ? -LINUX_ETIMEDOUT : 0;
}

static void signal_posted(KernelProcess *posted) {
    __ulock_wake(UL_COMPARE_AND_WAIT | ULF_WAKE_ALL, &posted->signal_events, 0);
}

static void route_signal(int signal, HostSignalRoute route) {
    int host = darwin_linux_to_darwin_sig(signal);
    if (!host || (engine_signals() & 1u << (host - 1))) return;
    // No SA_RESTART: a host call the signal interrupts fails with EINTR, and the kernel decides
    // whether the guest's call does too. The worker's kicks come as SIGURG: it stays caught.
    struct sigaction action = {.sa_sigaction = catch_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigfillset(&action.sa_mask);
    if (route == HOST_SIGNAL_IGNORE && host != SIGURG) action = (struct sigaction){.sa_handler = SIG_IGN};
    sigaction(host, &action, NULL);
}

// Darwin's default action of the signal, raised on this thread; Darwin has no real-time signals,
// whose default action ends the process. Returns once the process is continued, when the action
// was to stop it. Async-signal-safe.
static void default_action(int signal) {
    int host = darwin_linux_to_darwin_sig(signal);
    if (!host) _exit(128 + signal);
    struct sigaction action = {.sa_handler = SIG_DFL}, previous;
    sigemptyset(&action.sa_mask);
    sigaction(host, &action, &previous);
    sigset_t unblock, mask;
    sigemptyset(&unblock);
    sigaddset(&unblock, host);
    pthread_sigmask(SIG_UNBLOCK, &unblock, &mask);
    raise(host);
    pthread_sigmask(SIG_SETMASK, &mask, NULL);
    sigaction(host, &previous, NULL);
}

// Darwin's kill: the standard signals, to another process or a process group. Of a real-time
// signal only whether the receiver exists is known.
static int64_t host_kill(int32_t target, int signal) {
    return kill(target, darwin_linux_to_darwin_sig(signal)) ? -darwin_linux_errno(errno) : 0;
}

static int64_t send_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info) {
    if (kind == HOST_SIGNAL_THREAD) {
        if (!group || group == process.pid) {
            DarwinGuestThread *thread = darwin_guest_thread_find(target);
            if (thread) return info->ssi_signo ? kernel_signal_post(&process, &thread->task, kind, info) : 0;
            if (group) return -LINUX_ESRCH;
        }
        // A thread of another process: Darwin signals only processes, whose first thread's tid is
        // their pid.
        target = group ? group : target;
    } else if (target == process.pid) {
        return info->ssi_signo ? kernel_signal_post(&process, sender, kind, info) : 0;
    }
    return host_kill(target, (int)info->ssi_signo);
}

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted};
static const HostProc host_proc = {
    .route_signal = route_signal, .send_signal = send_signal, .default_action = default_action};
static const Host host_system = {.thread = &host_thread, .proc = &host_proc};

void darwin_guest_set_signal_engine(const DarwinSignalEngine *engine) {
    signal_engine = engine;
    kernel_signal_route_all(&process);
}

// The relay: after every signal posted, the signalfds look again and the threads that can take a
// signal are kicked out of their waits. It reads their masks without the process lock: a kick too
// many is harmless, and a thread that unblocks a signal takes it where that call ends.
static void *relay_signals(void *argument) {
    (void)argument;
    for (;;) {
        uint32_t seen = atomic_load_explicit(&process.signal_events, memory_order_acquire);
        kernel_signalfd_wake(&process);
        pthread_mutex_lock(&threads_lock);
        for (DarwinGuestThread *thread = threads; thread; thread = thread->next)
            if (kernel_signal_deliverable(&thread->task)) darwin_guest_kick(thread);
        pthread_mutex_unlock(&threads_lock);
        __ulock_wait2(UL_COMPARE_AND_WAIT, &process.signal_events, seen, 0, 0);
    }
    return NULL;
}

int darwin_guest_create_host_thread(pthread_t *thread, void *(*start)(void *), void *argument) {
    sigset_t all, mask;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &mask);
    int error = pthread_create(thread, NULL, start, argument);
    pthread_sigmask(SIG_SETMASK, &mask, NULL);
    return error;
}

static int start_relay(void) {
    pthread_t relay;
    int error = darwin_guest_create_host_thread(&relay, relay_signals, NULL);
    if (!error) pthread_detach(relay);
    return error;
}

// The guest starts with the signals ignored that the host ignored, as after execve.
static void inherit_ignored_signals(void) {
    for (int signal = 1; signal < 32; ++signal) {
        int host = darwin_linux_to_darwin_sig(signal);
        struct sigaction action;
        if (!host || host == SIGKILL || host == SIGSTOP || (engine_signals() & 1u << (host - 1))) continue;
        if (!sigaction(host, NULL, &action) && action.sa_handler == SIG_IGN)
            kernel_signal_action(&process, signal)->handler = KERNEL_SIG_IGN;
    }
}

// A fork child: the thread that forked is the process's only one, and nothing is pending.
static void signals_after_fork(void) {
    process.pid = getpid();
    // The relay may have held these as the parent forked.
    atomic_store_explicit(&process.signalfds_lock, 0, memory_order_relaxed);
    pthread_mutex_init(&threads_lock, NULL);
    threads = current_thread;
    if (current_thread) {
        current_thread->next = NULL;
        current_thread->host = pthread_self();
        atomic_store_explicit(&current_thread->kicked, 0, memory_order_relaxed);
        kernel_signal_on_fork(&current_thread->task);
    }
    if (start_relay()) _exit(125);
}

void darwin_guest_image(uint64_t base, size_t size, uint64_t brk) {
    task.brk = brk;
    task.image_base = base;
    task.image_size = size;
}

static int64_t job_call(JobRequest request, int argument, int *output) {
    JobReply reply;
    int file;
    int error = instance_job_call(task.broker, request, argument, &reply, &file);
    if (output) *output = file;
    else if (file >= 0) close(file);
    return error ? -darwin_linux_errno(error) : reply.value;
}

void darwin_guest_on_exec(void) {
    if (task.in_instance) job_call((JobRequest){.operation = JOB_EXEC}, -1, NULL);
    guest_fd_close_on_exec(&task.files);
    kernel_sysvipc_on_exec();
    kernel_signal_on_exec(kernel_current);
    process.vdso_sigreturn = 0; // the new program's vDSO sets it
}

// ---- Files ----------------------------------------------------------------------------------------

// A write found no reader: Linux's SIGPIPE goes to the writer (darwin_file.h).
static void broken_pipe(void) {
    LinuxSignalfdSiginfo info = {.ssi_signo = 13, .ssi_code = LINUX_SI_USER, .ssi_pid = (uint32_t)process.pid,
                                 .ssi_uid = guest_effective_uid()};
    kernel_signal_post(&process, kernel_current, HOST_SIGNAL_THREAD, &info);
}

// The host name of a Unix socket's guest path (GuestSockets.local_path), which the launcher keeps
// for the instance (local_namespace.h). A path is resolved through the mount table to a directory
// of one of the launcher's mounts and a path below it; an abstract name ("@name") goes as it is.
// Returns 0 or a host errno, as socket.c expects.
static int local_socket_path(enum GuestLocalOperation op, int socket, const char *path, char *name) {
    RootfsRequest request = {.nodes = {{-1, ROOT_MOUNT}, {-1, ROOT_MOUNT}}, .paths = {path, ""}, .socket = socket};
    RootfsReply reply;
    int file = -1, error;
    if (op == GUEST_LOCAL_NAME) {
        request.query = ROOTFS_SOCKET_NAME;
        request.socket = -1;
        error = rootfs_call(task.broker, &request, &reply, &file);
        if (!error && strlen(reply.path) >= GUEST_UNIX_PATH) error = ENAMETOOLONG;
        if (!error) strcpy(name, reply.path);
    } else {
        request.query = op == GUEST_LOCAL_BIND ? ROOTFS_SOCKET_BIND : ROOTFS_SOCKET_CONNECT;
        KernelPath resolved;
        if (path[0] == '@') {
            error = rootfs_call(task.broker, &request, &reply, &file);
        } else if ((error = kernel_path_resolve(&task.kernel_files, KERNEL_AT_FDCWD, path,
                                                op == GUEST_LOCAL_BIND ? KERNEL_PATH_ENTRY : KERNEL_PATH_FOLLOW,
                                                &resolved))) {
            error = rootfs_host_error(error);
        } else {
            const ProxyFs *fs = resolved.mount->ops == &proxy_fs_ops ? resolved.mount->fs : NULL;
            if (!fs) error = ENOENT; // only the launcher's directories hold sockets
            else {
                request.nodes[0] = (RootfsNode){(int)(intptr_t)resolved.node.handle, fs->mount};
                request.paths[0] = resolved.rest;
                error = rootfs_call(task.broker, &request, &reply, &file);
            }
            kernel_path_release(&resolved);
        }
    }
    if (file >= 0) close(file);
    return error;
}

static int pipe_guest(uint64_t address, uint64_t flags) {
    if (flags & ~(LINUX_O_NONBLOCK | LINUX_O_CLOEXEC)) return -22;
    int fds[2];
    if (guest_memory_prefix(task.memory, (GuestAddress){address}, sizeof(fds), GUEST_WRITE) != sizeof(fds))
        return -14;
    int pipes[2];
    if (pipe(pipes)) return -darwin_linux_errno(errno);
    for (size_t index = 0; index < 2; ++index) {
        if (fcntl(pipes[index], F_SETFD, FD_CLOEXEC) ||
            ((flags & LINUX_O_NONBLOCK) && fcntl(pipes[index], F_SETFL, O_NONBLOCK))) {
            int error = errno;
            close(pipes[0]);
            close(pipes[1]);
            return -darwin_linux_errno(error);
        }
    }
    GuestFdResource ends[2];
    int error = darwin_stream_file(pipes[0], &ends[0]);
    if (error) {
        close(pipes[1]);
        return error;
    }
    if ((error = darwin_stream_file(pipes[1], &ends[1]))) {
        guest_resource_close(ends[0]);
        return error;
    }
    unsigned descriptor_flags = flags & LINUX_O_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    fds[0] = guest_fd_add(&task.files, ends[0], descriptor_flags);
    if (fds[0] < 0) {
        guest_resource_close(ends[1]);
        return fds[0];
    }
    fds[1] = guest_fd_add(&task.files, ends[1], descriptor_flags);
    if (fds[1] < 0) {
        guest_fd_close(&task.files, fds[0]);
        return fds[1];
    }
    memcpy(guest_memory_data(task.memory, address), fds, sizeof(fds));
    return 0;
}

static int memfd_create_guest(uint64_t name_addr, uint64_t flags) {
    // Allow MFD_CLOEXEC(1) | MFD_ALLOW_SEALING(2) | MFD_NOEXEC_SEAL(8) | MFD_EXEC(16).
    if (flags & ~UINT64_C(0x1b)) return -LINUX_EINVAL;
    char label[250];
    int err = guest_copy_string(task.memory, name_addr, label, sizeof(label));
    if (err) return err;
    char path[PATH_MAX];
    const char suffix[] = "vmia-memfd.XXXXXX";
    size_t prefix = confstr(_CS_DARWIN_USER_TEMP_DIR, path, sizeof(path));
    if (!prefix || prefix > sizeof(path) - sizeof(suffix)) {
        snprintf(path, sizeof(path), "/tmp/%s", suffix);
    } else {
        memcpy(path + prefix - 1, suffix, sizeof(suffix));
    }
    int fd = mkstemp(path);
    if (fd < 0) return -darwin_linux_errno(errno);
    if (unlink(path) || fcntl(fd, F_SETFD, FD_CLOEXEC)) {
        int e = errno;
        close(fd);
        return -darwin_linux_errno(e);
    }
    uint32_t seals = (flags & 2u) ? 0u : DARWIN_SEAL_SEAL;
    if (flags & 8u) seals |= DARWIN_SEAL_EXEC;
    GuestFdResource resource;
    err = darwin_memfd_file(fd, label, seals, &resource);
    return err ? err : guest_fd_add(&task.files, resource, (flags & 1u) ? GUEST_FD_CLOEXEC : 0);
}

// execve: the program read through the mount table, with its interpreter (core/program.h), and
// loaded by the engine's exec, which replaces the old program only once everything else is done.
static int exec_guest(const uint64_t args[6]) {
    KernelProgram program = {0};
    int error = kernel_exec_copy(&task.kernel_files, task.memory, args[0], args[1], args[2], &program.exec);
    if (!error) error = kernel_program_prepare(&task.kernel_files, GUEST_AARCH64, &program);
    if (!error) error = task.exec(&program);
    if (!error) darwin_guest_show_program(&program);
    kernel_program_release(&program);
    return error;
}

int darwin_guest_first_program(int elf, size_t argc, char *const argv[], size_t envc, char *const envp[],
                               KernelProgram *program) {
    *program = (KernelProgram){0};
    int error;
    if (elf < 0) {
        error = kernel_exec_open(&task.kernel_files, argv[0], argc, argv, envc, envp, &program->exec);
    } else {
        GuestFdResource resource;
        error = darwin_native_file(elf, &resource);
        GuestFileDescription *file = error ? NULL : guest_file_create(&task.files, resource);
        if (!error && !file) error = -LINUX_ENOMEM;
        if (!error) error = kernel_exec_file(&task.kernel_files, file, argv[0], argc, argv, envc, envp, &program->exec);
    }
    return error ? error : kernel_program_prepare(&task.kernel_files, GUEST_AARCH64, program);
}

void darwin_guest_show_program(const KernelProgram *program) { kernel_program_show(&vfs, program); }

// The guest's mount table: the launcher's host directories, the kernel's file systems over them,
// and the lower layers below / (the default /etc files) and /dev (darwin_devices_ops).
static int mount_file_systems(void) {
    KernelFiles *files = &task.kernel_files;
    kernel_files_init(files, &task.files, GUEST_AARCH64, &darwin_io_hooks);
    if (proxy_fs_mount(task.mounts, task.broker, files)) return -1;
    kernel_vfs_init(&vfs, GUEST_AARCH64, KERNEL_VFS_MOUNT_PROC | KERNEL_VFS_MOUNT_DEV | KERNEL_VFS_MOUNT_SYS,
                    task.memory, &task.files, darwin_vfs_random, darwin_vfs_pid, darwin_vfs_ppid);
    vfs.proc.describe_host_fd = darwin_file_describe;
    if (kernel_vfs_mount(&vfs, files)) return -1;
    // The table is complete, so its entries stay where they are.
    const char *rest;
    KernelMount *root = (KernelMount *)kernel_files_find_mount(files, "/", &rest);
    task.devices = (KernelMount){.prefix = "/dev", .ops = &darwin_devices_ops, .fs = root};
    for (unsigned i = 0; i < files->mount_count; ++i) {
        KernelMount *mount = &files->mounts[i];
        if (mount == root) mount->fallback = &vfs.etc;
        else if (!strcmp(mount->prefix, task.devices.prefix)) mount->fallback = &task.devices;
    }
    return 0;
}

// The worker's standard streams are the guest's; a closed one stays closed.
static int install_standard_streams(void) {
    for (int fd = 0; fd < 3; ++fd) {
        if (fcntl(fd, F_GETFD) < 0) continue;
        GuestFdResource stream;
        if (darwin_stream_file(fd, &stream) || guest_fd_install(&task.files, fd, stream, 0) < 0) return -1;
    }
    return 0;
}

int darwin_guest_init(GuestMemory *memory, int broker, int in_instance, DarwinGuestExec exec,
                      pthread_mutex_t *process_lock) {
    process = (KernelProcess){.machine = GUEST_AARCH64, .pid = getpid(), .abi = &guest_abi_aarch64,
                              .host = &host_system, .memory = memory};
    task.memory = memory;
    task.broker = broker;
    task.in_instance = in_instance;
    task.exec = exec;
    task.lock = process_lock;
    task.initial_pid = getpid();
    for (size_t i = 0; i < 16; ++i)
        task.rlimits[i][0] = task.rlimits[i][1] = UINT64_MAX;
    task.rlimits[3][0] = memory->stack.size;
    task.rlimits[7][0] = task.rlimits[7][1] = GUEST_FD_LIMIT;
    uint64_t init_caps = guest_effective_uid() == 0u ? UINT64_C(0x1ffffffffff) : 0u;
    task.cap_effective = init_caps;
    task.cap_permitted = init_caps;
    task.cap_inheritable = 0u;
    guest_fd_table_init(&task.files);
    inherit_ignored_signals();
    kernel_signal_route_all(&process);
    if (start_relay()) return -1;
    sockets = (GuestSockets){.memory = memory, .files = &task.files, .unlock = unlock_sockets, .lock = lock_sockets,
                             .local_path = in_instance ? local_socket_path : NULL};
    darwin_fd_events_init(&task.files, memory, process_lock);
    darwin_files_init(&(DarwinFileHost){.table = &task.files, .block = &darwin_io_hooks, .broker = broker,
                                        .in_instance = in_instance, .broken_pipe = broken_pipe});
    return mount_file_systems() || install_standard_streams() ? -1 : 0;
}

static int wait_guest(int pid, uint64_t address, uint64_t options, uint64_t usage) {
    if (options & ~UINT64_C(0x4000000b)) return -22;
    int status = 0;
    if (address && guest_memory_prefix(task.memory, (GuestAddress){address}, sizeof(status), GUEST_WRITE)
                   != sizeof(status))
        return -14;
    if (usage && guest_memory_prefix(task.memory, (GuestAddress){usage}, 144, GUEST_WRITE) != 144)
        return -14;
    int flags = 0;
    if (options & 1) flags |= WNOHANG;
    if (options & 2) flags |= WUNTRACED;
    if (options & 8) flags |= WCONTINUED;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    pid_t result;
    int error = 0;
    if (!(flags & WNOHANG)) {
        for (;;) {
            exec_host_block();
            pthread_mutex_unlock(task.lock);
            result = wait4(pid, &status, flags, usage ? &ru : NULL);
            error = errno;
            pthread_mutex_lock(task.lock);
            exec_host_unblock();
            // A signal the guest does not take (one ignored, or the worker's kick) does not end the wait.
            if (result >= 0 || error != EINTR || kernel_signal_deliverable(kernel_current)) break;
        }
    } else {
        result = wait4(pid, &status, flags, usage ? &ru : NULL);
        error = errno;
    }
    if (result < 0) return -darwin_linux_errno(error);
    if (result && address) {
        int guest_status = 0;
        if (WIFEXITED(status)) guest_status = WEXITSTATUS(status) << 8;
        else if (WIFSIGNALED(status)) {
            int signal = darwin_darwin_to_linux_sig(WTERMSIG(status));
            guest_status = (signal & 0x7f) | (WCOREDUMP(status) ? 0x80 : 0);
        } else if (WIFSTOPPED(status)) {
            int signal = darwin_darwin_to_linux_sig(WSTOPSIG(status));
            guest_status = (signal << 8) | 0x7f;
        } else if (WIFCONTINUED(status)) guest_status = 0xffff;
        if (guest_memory_prefix(task.memory, (GuestAddress){address}, sizeof(guest_status), GUEST_WRITE) == sizeof(guest_status))
            memcpy(guest_memory_data(task.memory, address), &guest_status, sizeof(guest_status));
    }
    if (result && usage) {
        int64_t lru[18] = {
            ru.ru_utime.tv_sec, ru.ru_utime.tv_usec,
            ru.ru_stime.tv_sec, ru.ru_stime.tv_usec,
            ru.ru_maxrss / 1024, ru.ru_ixrss, ru.ru_idrss, ru.ru_isrss,
            ru.ru_minflt, ru.ru_majflt, ru.ru_nswap,
            ru.ru_inblock, ru.ru_oublock, ru.ru_msgsnd, ru.ru_msgrcv,
            ru.ru_nsignals, ru.ru_nvcsw, ru.ru_nivcsw,
        };
        if (guest_memory_prefix(task.memory, (GuestAddress){usage}, sizeof(lru), GUEST_WRITE) == sizeof(lru))
            memcpy(guest_memory_data(task.memory, usage), lru, sizeof(lru));
    }
    return result;
}

static int copy_guest_value(uint64_t address, void *value, size_t size, int writing) {
    if (guest_memory_prefix(task.memory, (GuestAddress){address}, size, writing ? GUEST_WRITE : GUEST_READ) != size)
        return -14;
    void *guest = guest_memory_data(task.memory, address);
    if (writing) memcpy(guest, value, size);
    else memcpy(value, guest, size);
    return 0;
}

// The shadow engine runs guest code only from translations; the native engine executes it in place.
static int is_translated_memory(void) {
    return exec_hooks()->translates_all;
}

static int darwin_protection(uint64_t protection) {
    int result = 0;
    if ((protection & 1) || ((protection & 4) && is_translated_memory())) result |= PROT_READ;
    if (protection & 2) result |= PROT_WRITE;
    return result;
}

static unsigned guest_permissions(uint64_t protection) {
    return ((protection & 1) ? GUEST_READ : 0) | ((protection & 2) ? GUEST_WRITE : 0) |
           ((protection & 4) ? GUEST_EXEC | (is_translated_memory() ? 0 : GUEST_SHADOW_EXEC) : 0);
}

static int can_protect(uint64_t protection) {
    return !(protection & ~UINT64_C(7)) &&
           (!(protection & 4) || is_translated_memory() || ((protection & 1) && guest_code_available()));
}

enum MemoryChange { MEMORY_PROTECT, MEMORY_UNMAP, MEMORY_REPLACE, MEMORY_REPLACE_SHARED };
static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   int file, uint64_t offset);

int darwin_guest_file(int fd) {
    const GuestFdResource *file = guest_fd_get(&task.files, fd);
    return file ? darwin_file_mappable(file) : -1;
}

static int64_t map_guest(const uint64_t args[6]) {
    int fd = -1;
    size_t mask = task.memory->page_size - 1;
    if (!args[1] || args[1] > SIZE_MAX - mask) return -LINUX_EINVAL;
    uint64_t raw_flags = args[3];
    uint64_t sharing = raw_flags & 3u;
    if (sharing != 1u && sharing != 2u) return -LINUX_EINVAL; // Must be MAP_SHARED(1) or MAP_PRIVATE(2)
    int is_shared = (sharing == 1u);
    int is_fixed = (raw_flags & 0x10u) != 0;
    int is_fixed_noreplace = (raw_flags & 0x100000u) != 0;
    int is_anon = (raw_flags & 0x20u) != 0;
    uint64_t known = 3u | 0x10u | 0x20u | 0x100u | 0x2000u | LINUX_MAP_NORESERVE | 0x8000u |
                     LINUX_MAP_STACK | 0x100000u;
    if (raw_flags & ~known) return -LINUX_EINVAL;
    if ((is_fixed || is_fixed_noreplace) && ((args[0] & mask) || !args[0])) return -LINUX_EINVAL;
    size_t size = (args[1] + mask) & ~mask;
    if (size > UINT64_MAX - args[0] && (is_fixed || is_fixed_noreplace)) return -LINUX_ENOMEM;
    if (!can_protect(args[2])) return -LINUX_EINVAL;
    if ((args[5] & mask) || args[5] > INT64_MAX) return -LINUX_EINVAL;

    int translated = is_translated_memory();
    if (!is_anon) {
        const GuestFdResource *res = guest_fd_get(&task.files, (int)(uint32_t)args[4]);
        if (!res) return -LINUX_EBADF;
        fd = darwin_file_mappable(res);
        if (fd < 0) return -LINUX_ENODEV;
        if (is_shared && guest_jit_backing_fd(fd)) return guest_jit_map(task.memory, fd, args);
        struct stat info;
        if (fstat(fd, &info)) return -darwin_linux_errno(errno);
        if (!S_ISREG(info.st_mode)) return -LINUX_ENODEV;
        int acc = fcntl(fd, F_GETFL);
        if (acc < 0) return -darwin_linux_errno(errno);
        acc &= O_ACCMODE;
        if (acc == O_WRONLY) return -LINUX_EACCES;
        if (is_shared && (args[2] & 2u) && acc == O_RDONLY) return -LINUX_EACCES;
        if (is_shared && (args[2] & 2u)) {
            uint32_t mseals = 0;
            if (!darwin_file_seals(fd, &mseals) && (mseals & (DARWIN_SEAL_WRITE | DARWIN_SEAL_FUTURE_WRITE)))
                return -LINUX_EPERM;
        }
        if (is_fixed || is_fixed_noreplace) {
            if (is_fixed_noreplace && !mm_range_free(task.memory, args[0], size)) return -LINUX_EEXIST;
            enum MemoryChange mc = is_shared ? MEMORY_REPLACE_SHARED : MEMORY_REPLACE;
            int64_t result = change_guest_memory(args[0], size, args[2], mc, fd, args[5]);
            return result ? result : (int64_t)args[0];
        }
    } else {
        if (is_fixed || is_fixed_noreplace) {
            if (is_fixed_noreplace && !mm_range_free(task.memory, args[0], size)) return -LINUX_EEXIST;
            if (((args[2] & 4u) && !translated) || guest_jit_overlaps(args[0], size)) return -LINUX_EACCES;
            enum MemoryChange mc = is_shared ? MEMORY_REPLACE_SHARED : MEMORY_REPLACE;
            int64_t result = change_guest_memory(args[0], size, args[2], mc, -1, 0);
            return result ? result : (int64_t)args[0];
        }
    }

    int flags = (is_shared ? MAP_SHARED : MAP_PRIVATE) | (is_anon ? MAP_ANON : 0);
    if (task.memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -LINUX_ENOMEM;
    GuestRegion *regions = realloc(task.memory->regions, (task.memory->region_count + 1) * sizeof(*regions));
    if (!regions) return -LINUX_ENOMEM;
    task.memory->regions = regions;
    void *hint = translated && is_anon ? (void *)(uintptr_t)args[0] : NULL;
    void *address = mmap(hint, size, darwin_protection(args[2]), flags, fd, is_anon ? 0 : (off_t)args[5]);
    if (address == MAP_FAILED) return -darwin_linux_errno(errno);
    unsigned permissions = guest_permissions(args[2]) | (is_anon ? GUEST_ANONYMOUS : 0);
    regions[task.memory->region_count++] = (GuestRegion){{(uintptr_t)address}, size, permissions};
    return (intptr_t)address;
}

static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   int file, uint64_t offset) {
    size_t mask = task.memory->page_size - 1;
    if ((start & mask) || size > SIZE_MAX - mask) return -22;
    if (!size) return change == MEMORY_PROTECT ? 0 : -22;
    if (!can_protect(protection)) return -13;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    uint64_t end = start + size;
    if (start < task.image_base + task.image_size && task.image_base < end) {
        if (change != MEMORY_PROTECT) return -22;
        if (guest_jit_active()) return -13;
    }
    int is_replace = (change == MEMORY_REPLACE || change == MEMORY_REPLACE_SHARED);
    GuestMemory without_stack = *task.memory;
    without_stack.stack.size = 0;
    if (is_replace) {
        if (!start) return -LINUX_EINVAL;
        if (task.memory->stack.size &&
            start < task.memory->stack.start.value + task.memory->stack.size &&
            end > task.memory->stack.start.value)
            return -LINUX_ENOMEM;
    } else {
        if (guest_memory_prefix(&without_stack, (GuestAddress){start}, size, 0) != size)
            return -12;
    }
    size_t count = task.memory->region_count;
    if (count >= SIZE_MAX / sizeof(GuestRegion) - 3) return -12;
    GuestRegion *updated = malloc((count + 3) * sizeof(*updated));
    if (!updated) return -12;
    size_t used = 0;
    int translated = is_translated_memory();
    for (size_t index = 0; index < count; ++index) {
        GuestRegion region = task.memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) {
            updated[used++] = region;
            continue;
        }
        if ((is_replace && file < 0 && !translated && !(region.permissions & GUEST_ANONYMOUS)) ||
            (!translated && (region.permissions & GUEST_EXEC) &&
             !(region.permissions & GUEST_SHADOW_EXEC)) ||
            (!translated && (protection & 4) && !(region.permissions & GUEST_ANONYMOUS))) {
            free(updated);
            return -13;
        }
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        if (low < from) updated[used++] = (GuestRegion){{low}, from - low, region.permissions};
        if (change == MEMORY_PROTECT) {
            unsigned anonymous = region.permissions & GUEST_ANONYMOUS;
            updated[used++] = (GuestRegion){{from}, to - from, guest_permissions(protection) | anonymous};
        }
        if (high > to) updated[used++] = (GuestRegion){{to}, high - to, region.permissions};
    }
    if (is_replace) {
        updated[used++] = (GuestRegion){{start}, size,
            guest_permissions(protection) | (file < 0 ? GUEST_ANONYMOUS : 0)};
    }
    void *address = guest_memory_data(task.memory, start);
    exec_invalidate(start, size);
    int result;
    if (is_replace) {
        int mflags = MAP_FIXED | (change == MEMORY_REPLACE_SHARED ? MAP_SHARED : MAP_PRIVATE) |
                     (file < 0 ? MAP_ANON : 0);
        result = mmap(address, (size_t)size, darwin_protection(protection), mflags, file, (off_t)offset) == MAP_FAILED ? -1 : 0;
    } else if (change == MEMORY_UNMAP)
        result = munmap(address, (size_t)size);
    else
        result = mprotect(address, (size_t)size, darwin_protection(protection));
    if (result) {
        int error = errno;
        free(updated);
        return -darwin_linux_errno(error);
    }
    free(task.memory->regions);
    task.memory->regions = updated;
    task.memory->region_count = used;
    return 0;
}

static int64_t mremap_guest(const uint64_t args[6]) {
    uint64_t old_addr = args[0], old_size = args[1], new_size = args[2], flags = args[3], new_addr = args[4];
    uint64_t a_old = 0, a_new = 0;
    unsigned perms = 0;
    int err = mm_validate_mremap(task.memory, old_addr, old_size, new_size, flags, new_addr,
                                 &a_old, &a_new, &perms);
    if (err) return err;
    if ((old_addr < task.image_base + task.image_size && task.image_base < old_addr + a_old) ||
        guest_jit_overlaps(old_addr, a_old))
        return -LINUX_EINVAL;

    unsigned prot = mm_linux_prot_from_perms(perms);
    if (!can_protect(prot)) return -LINUX_EACCES;
    int fixed = (flags & LINUX_MREMAP_FIXED) != 0;

    if (!fixed && a_new == a_old) return (int64_t)old_addr;

    if (!fixed && a_new < a_old) {
        int64_t uerr = change_guest_memory(old_addr + a_new, a_old - a_new, 0, MEMORY_UNMAP, -1, 0);
        return uerr ? uerr : (int64_t)old_addr;
    }

    if (!fixed && a_new > a_old) {
        uint64_t tail = old_addr + a_old;
        uint64_t grow = a_new - a_old;
        if (mm_range_free(task.memory, tail, grow) &&
            task.memory->region_count < SIZE_MAX / sizeof(GuestRegion) - 1) {
            void *ext = mmap((void *)(uintptr_t)tail, (size_t)grow, darwin_protection(prot),
                             MAP_ANON | MAP_PRIVATE, -1, 0);
            if (ext == (void *)(uintptr_t)tail) {
                GuestRegion *regions = realloc(task.memory->regions,
                                               (task.memory->region_count + 1) * sizeof(*regions));
                if (!regions) {
                    munmap(ext, (size_t)grow);
                    return -LINUX_ENOMEM;
                }
                task.memory->regions = regions;
                regions[task.memory->region_count++] =
                    (GuestRegion){{tail}, grow, guest_permissions(prot) | GUEST_ANONYMOUS};
                return (int64_t)old_addr;
            }
            if (ext != MAP_FAILED) munmap(ext, (size_t)grow);
        }
        if (!(flags & LINUX_MREMAP_MAYMOVE)) return -LINUX_ENOMEM;
    }

    uint64_t copy_len = a_old < a_new ? a_old : a_new;
    void *dest_ptr = MAP_FAILED;
    if (fixed) {
        if ((new_addr < task.image_base + task.image_size && task.image_base < new_addr + a_new) ||
            guest_jit_overlaps(new_addr, a_new))
            return -LINUX_EINVAL;
        if (task.memory->stack.size &&
            new_addr < task.memory->stack.start.value + task.memory->stack.size &&
            new_addr + a_new > task.memory->stack.start.value)
            return -LINUX_EINVAL;
        // Split/remove any overlapping regions at [new_addr, new_addr + a_new) and insert new region.
        size_t count = task.memory->region_count;
        if (count >= SIZE_MAX / sizeof(GuestRegion) - 3) return -LINUX_ENOMEM;
        GuestRegion *updated = malloc((count + 3) * sizeof(*updated));
        if (!updated) return -LINUX_ENOMEM;
        size_t used = 0;
        uint64_t d_end = new_addr + a_new;
        for (size_t i = 0; i < count; ++i) {
            GuestRegion r = task.memory->regions[i];
            uint64_t rl = r.start.value, rh = rl + r.size;
            if (rl >= d_end || rh <= new_addr) {
                updated[used++] = r;
                continue;
            }
            if (!(r.permissions & GUEST_ANONYMOUS)) {
                free(updated);
                return -LINUX_EACCES;
            }
            if (rl < new_addr) updated[used++] = (GuestRegion){{rl}, new_addr - rl, r.permissions};
            if (rh > d_end) updated[used++] = (GuestRegion){{d_end}, rh - d_end, r.permissions};
        }
        exec_invalidate(new_addr, a_new);
        dest_ptr = mmap((void *)(uintptr_t)new_addr, (size_t)a_new, PROT_READ | PROT_WRITE,
                        MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
        if (dest_ptr == MAP_FAILED) {
            int e = errno;
            free(updated);
            return -darwin_linux_errno(e);
        }
        mm_copy_readable(task.memory, dest_ptr, old_addr, copy_len);
        if (darwin_protection(prot) != (PROT_READ | PROT_WRITE))
            mprotect(dest_ptr, (size_t)a_new, darwin_protection(prot));
        updated[used++] = (GuestRegion){{new_addr}, a_new, guest_permissions(prot) | GUEST_ANONYMOUS};
        free(task.memory->regions);
        task.memory->regions = updated;
        task.memory->region_count = used;
        change_guest_memory(old_addr, a_old, 0, MEMORY_UNMAP, -1, 0);
        return (int64_t)new_addr;
    }

    if (task.memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -LINUX_ENOMEM;
    GuestRegion *regions = realloc(task.memory->regions, (task.memory->region_count + 1) * sizeof(*regions));
    if (!regions) return -LINUX_ENOMEM;
    task.memory->regions = regions;
    dest_ptr = mmap(NULL, (size_t)a_new, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (dest_ptr == MAP_FAILED) return -darwin_linux_errno(errno);
    mm_copy_readable(task.memory, dest_ptr, old_addr, copy_len);
    if (darwin_protection(prot) != (PROT_READ | PROT_WRITE) &&
        mprotect(dest_ptr, (size_t)a_new, darwin_protection(prot))) {
        int e = errno;
        munmap(dest_ptr, (size_t)a_new);
        return -darwin_linux_errno(e);
    }
    task.memory->regions[task.memory->region_count++] =
        (GuestRegion){{(uintptr_t)dest_ptr}, a_new, guest_permissions(prot) | GUEST_ANONYMOUS};
    change_guest_memory(old_addr, a_old, 0, MEMORY_UNMAP, -1, 0);
    return (int64_t)(uintptr_t)dest_ptr;
}

static int64_t guest_madvise(uint64_t start, uint64_t size, uint64_t advice) {
    size_t mask = task.memory->page_size - 1;
    if ((start & mask) || size > SIZE_MAX - mask) return -22;
    if (advice != 4) {
        switch (advice) {
        case 0:  // MADV_NORMAL
        case 1:  // MADV_RANDOM
        case 2:  // MADV_SEQUENTIAL
        case 3:  // MADV_WILLNEED
        case 8:  // MADV_FREE
        case 10: // MADV_DONTFORK
        case 11: // MADV_DOFORK
        case 12: // MADV_MERGEABLE
        case 13: // MADV_UNMERGEABLE
        case 14: // MADV_HUGEPAGE
        case 15: // MADV_NOHUGEPAGE
        case 16: // MADV_DONTDUMP
        case 17: // MADV_DODUMP
        case 18: // MADV_WIPEONFORK
        case 19: // MADV_KEEPONFORK
            return 0;
        default:
            return -22;
        }
    }
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    if (guest_memory_prefix(task.memory, (GuestAddress){start}, size, GUEST_ANONYMOUS) != size)
        return -12;
    uint64_t end = start + size;
    for (size_t index = 0; index < task.memory->region_count; ++index) {
        GuestRegion region = task.memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) continue;
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        unsigned read = GUEST_READ | (is_translated_memory() ? GUEST_EXEC : 0);
        int protection = (region.permissions & read ? PROT_READ : 0) |
                         (region.permissions & GUEST_WRITE ? PROT_WRITE : 0);
        // The range is private anonymous memory owned by this worker. Replace
        // it with zero-fill pages while preserving its existing access rights.
        exec_invalidate(from, to - from);
        if (mmap(guest_memory_data(task.memory, from), to - from, protection,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
            return -darwin_linux_errno(errno);
    }
    return 0;
}

static int64_t guest_mincore(uint64_t start, uint64_t length, uint64_t vec_addr) {
    size_t page = task.memory->page_size;
    size_t mask = page - 1;
    if (start & mask) return -22;
    if (!length) return 0;
    if (length > SIZE_MAX - mask) return -12;
    size_t aligned = (length + mask) & ~mask;
    if (aligned > UINT64_MAX - start) return -12;
    size_t npages = aligned / page;
    if (guest_memory_prefix(task.memory, (GuestAddress){vec_addr}, npages, GUEST_WRITE) != npages)
        return -14;
    if (guest_memory_prefix(task.memory, (GuestAddress){start}, aligned, 0) != aligned)
        return -12;
    char *vec = guest_memory_data(task.memory, vec_addr);
    if (mincore(guest_memory_data(task.memory, start), aligned, vec) != 0)
        return -darwin_linux_errno(errno);
    for (size_t i = 0; i < npages; ++i)
        vec[i] = (char)(vec[i] & 1);
    return 0;
}

static int64_t guest_random(const uint64_t args[6]) {
    if ((args[2] & ~UINT64_C(7)) || (args[2] & 6) == 6) return -22;
    if (!args[1]) return 0;
    size_t limit = INT32_MAX & ~(task.memory->page_size - 1);
    size_t request = args[1] < limit ? (size_t)args[1] : limit;
    size_t size = guest_memory_prefix(task.memory, (GuestAddress){args[0]}, request, GUEST_WRITE);
    if (!size) return -14;
    arc4random_buf(guest_memory_data(task.memory, args[0]), size);
    return (int64_t)size;
}

static int sample_clock(uint32_t id, int resolution, int64_t output[2]) {
    static const clockid_t clocks[] = {
        CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_PROCESS_CPUTIME_ID, CLOCK_THREAD_CPUTIME_ID,
        CLOCK_UPTIME_RAW, CLOCK_REALTIME, CLOCK_UPTIME_RAW, CLOCK_MONOTONIC,
    };
    if (id >= sizeof(clocks) / sizeof(clocks[0])) return -22;
    int coarse = id == 5 || id == 6;
    struct timespec value;
    if (coarse && resolution) {
        value = (struct timespec){.tv_nsec = 1000000};
    } else {
        int error = resolution ? clock_getres(clocks[id], &value) : clock_gettime(clocks[id], &value);
        if (error) return -darwin_linux_errno(errno);
        if (coarse) value.tv_nsec -= value.tv_nsec % 1000000;
    }
    output[0] = value.tv_sec;
    output[1] = value.tv_nsec;
    return 0;
}

static int64_t guest_nanosleep(uint64_t request, uint64_t remainder) {
    int64_t time[2];
    if (copy_guest_value(request, time, sizeof(time), 0)) return -14;
    if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000000) return -22;
    struct timespec delay = {time[0], time[1]}, left = {0, 0};
    int status, error;
    for (;;) {
        exec_host_block();
        pthread_mutex_unlock(task.lock);
        status = nanosleep(&delay, &left);
        error = errno;
        pthread_mutex_lock(task.lock);
        exec_host_unblock();
        if (!status || error != EINTR || kernel_signal_deliverable(kernel_current)) break;
        delay = left;
    }
    if (!status) return 0;
    if (error == EINTR && remainder) {
        int64_t output[] = {left.tv_sec, left.tv_nsec};
        if (copy_guest_value(remainder, output, sizeof(output), 1)) return -14;
    }
    return -darwin_linux_errno(error);
}

static int64_t fork_guest(void) {
    if (!task.in_instance) {
        pid_t child = fork();
        if (!child) {
            darwin_futex_reset_after_fork();
            signals_after_fork();
            darwin_fd_events_after_fork();
            kernel_sysvipc_after_fork();
        }
        return child < 0 ? -darwin_linux_errno(errno) : child;
    }
    int ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ready)) return -darwin_linux_errno(errno);
    pid_t child = fork();
    if (!child) {
        close(ready[1]);
        char byte;
        ssize_t result;
        do { result = read(ready[0], &byte, sizeof(byte)); } while (result < 0 && errno == EINTR);
        close(ready[0]);
        if (result != sizeof(byte)) _exit(125);
        darwin_futex_reset_after_fork();
        signals_after_fork();
        darwin_fd_events_after_fork();
        kernel_sysvipc_after_fork();
        return 0;
    }
    int error = errno;
    close(ready[0]);
    int64_t result = child < 0 ? -darwin_linux_errno(error) :
        job_call((JobRequest){.operation = JOB_FORK, .target = child}, -1, NULL);
    if (!result) {
        char byte = 0;
        ssize_t written;
        do { written = send(ready[1], &byte, sizeof(byte), MSG_NOSIGNAL); } while (written < 0 && errno == EINTR);
        if (written != sizeof(byte)) result = -darwin_linux_errno(errno);
    }
    close(ready[1]);
    if (child > 0 && result < 0)
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
    return result < 0 ? result : child;
}

// The backing file of the System V objects. In an instance it is shared by the instance's
// processes, so it is created with its owner's mode, not the guest's umask, below the guest's /tmp.
static int sysv_open_backing(size_t total_size) {
    int fd = -1;
    if (task.broker >= 0) {
        KernelPath path;
        int error = kernel_path_resolve(&task.kernel_files, KERNEL_AT_FDCWD, "/tmp/.vmia-sysvipc", KERNEL_PATH_FOLLOW,
                                        &path);
        if (error) return error;
        KernelOpened opened = {0};
        const KernelMount *mount = path.mount;
        error = mount->ops->open
                    ? mount->ops->open(mount->fs, path.node, path.rest, KOPEN_RDWR | KOPEN_CREAT, 0600, &opened)
                    : -LINUX_EROFS;
        kernel_path_release(&path);
        if (error) return error;
        int host = darwin_file_mappable(kernel_opened_resource(&opened));
        fd = host < 0 ? -1 : fcntl(host, F_DUPFD_CLOEXEC, 0);
        error = host < 0 ? -LINUX_EIO : fd < 0 ? -darwin_linux_errno(errno) : 0;
        kernel_opened_release(&opened);
        if (error) return error;
    } else {
        char tmpl[] = "/tmp/vmia-sysvipc.XXXXXX";
        fd = mkstemp(tmpl);
        if (fd < 0) return -darwin_linux_errno(errno);
        unlink(tmpl);
    }
    struct stat st;
    if (fstat(fd, &st) == 0 && (size_t)st.st_size < total_size) {
        if (ftruncate(fd, (off_t)total_size) < 0) {
            int e = errno;
            close(fd);
            return -darwin_linux_errno(e);
        }
    }
    (void)fcntl(fd, F_SETFD, FD_CLOEXEC);
    return fd;
}

static void sysv_unlock(void) {
    exec_host_block();
    pthread_mutex_unlock(task.lock);
}

static void sysv_lock(void) {
    pthread_mutex_lock(task.lock);
    exec_host_unblock();
}

static int sysv_map_add(uint64_t addr, uint64_t size, unsigned perms) {
    if (task.memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -LINUX_ENOMEM;
    GuestRegion *regions = realloc(task.memory->regions, (task.memory->region_count + 1) * sizeof(*regions));
    if (!regions) return -LINUX_ENOMEM;
    task.memory->regions = regions;
    regions[task.memory->region_count++] = (GuestRegion){{addr}, size, perms};
    return 0;
}

static int sysv_map_remove(uint64_t addr, uint64_t size) {
    exec_invalidate(addr, size);
    size_t count = task.memory->region_count;
    size_t out = 0;
    uint64_t end = addr + size;
    for (size_t i = 0; i < count; ++i) {
        GuestRegion r = task.memory->regions[i];
        if (r.start.value == addr && r.start.value + r.size == end) continue;
        task.memory->regions[out++] = r;
    }
    task.memory->region_count = out;
    return 0;
}

static int64_t guest_msync(uint64_t start, uint64_t length, uint64_t flags) {
    // Linux: MS_ASYNC=1, MS_INVALIDATE=2, MS_SYNC=4
    if ((flags & ~UINT64_C(7)) || (flags & 5u) == 5u) return -LINUX_EINVAL;
    size_t mask = task.memory->page_size - 1;
    if (start & mask) return -LINUX_EINVAL;
    if (!length) return 0;
    if (length > SIZE_MAX - mask) return -LINUX_ENOMEM;
    size_t aligned = (length + mask) & ~mask;
    if (aligned > UINT64_MAX - start) return -LINUX_ENOMEM;
    if (guest_memory_prefix(task.memory, (GuestAddress){start}, aligned, 0) != aligned)
        return -LINUX_ENOMEM;
    int dflags = ((flags & 1u) ? MS_ASYNC : 0) |
                 ((flags & 2u) ? MS_INVALIDATE : 0) |
                 ((flags & 4u) ? MS_SYNC : 0);
    if (!dflags) return 0;
    return msync(guest_memory_data(task.memory, start), aligned, dflags) ? -darwin_linux_errno(errno) : 0;
}

static int64_t guest_clock_nanosleep(uint64_t clk, uint64_t flags, uint64_t request, uint64_t remainder) {
    if (clk != 0 && clk != 1 && clk != 7) return -LINUX_EINVAL; // REALTIME(0), MONOTONIC(1), BOOTTIME(7)
    if (flags & ~UINT64_C(1)) return -LINUX_EINVAL; // TIMER_ABSTIME(1)
    if (!(flags & 1u)) return guest_nanosleep(request, remainder);
    int64_t req[2];
    if (copy_guest_value(request, req, sizeof(req), 0)) return -LINUX_EFAULT;
    if (req[0] < 0 || req[1] < 0 || req[1] >= 1000000000) return -LINUX_EINVAL;
    int64_t now[2];
    int err = sample_clock((uint32_t)clk, 0, now);
    if (err) return err;
    int64_t ds = req[0] - now[0];
    int64_t dn = req[1] - now[1];
    if (dn < 0) { --ds; dn += 1000000000; }
    if (ds < 0 || (ds == 0 && dn <= 0)) return 0;
    struct timespec delay = {(time_t)ds, (long)dn}, left = {0, 0};
    int status, syserr;
    for (;;) {
        exec_host_block();
        pthread_mutex_unlock(task.lock);
        status = nanosleep(&delay, &left);
        syserr = errno;
        pthread_mutex_lock(task.lock);
        exec_host_unblock();
        if (!status || syserr != EINTR || kernel_signal_deliverable(kernel_current)) break;
        delay = left;
    }
    return !status ? 0 : -darwin_linux_errno(syserr);
}

static int64_t guest_getrusage(int32_t who, uint64_t addr) {
    int dwho;
    if (who == 0) dwho = RUSAGE_SELF;
    else if (who == -1) dwho = RUSAGE_CHILDREN;
    else if (who == 1) dwho = RUSAGE_SELF; // RUSAGE_THREAD approximated by RUSAGE_SELF on Darwin
    else return -LINUX_EINVAL;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    if (getrusage(dwho, &ru) < 0) return -darwin_linux_errno(errno);
    int64_t lru[18] = {
        ru.ru_utime.tv_sec, ru.ru_utime.tv_usec,
        ru.ru_stime.tv_sec, ru.ru_stime.tv_usec,
        ru.ru_maxrss / 1024, ru.ru_ixrss, ru.ru_idrss, ru.ru_isrss,
        ru.ru_minflt, ru.ru_majflt, ru.ru_nswap,
        ru.ru_inblock, ru.ru_oublock, ru.ru_msgsnd, ru.ru_msgrcv,
        ru.ru_nsignals, ru.ru_nvcsw, ru.ru_nivcsw,
    };
    return copy_guest_value(addr, lru, sizeof(lru), 1);
}

static int64_t guest_capget(uint64_t hdr_addr, uint64_t data_addr) {
    enum { CAP_V1 = 0x19980330u, CAP_V2 = 0x20071026u, CAP_V3 = 0x20080522u };
    struct { uint32_t version; int32_t pid; } hdr;
    if (copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 0)) return -LINUX_EFAULT;
    if (!data_addr) {
        if (hdr.version != CAP_V1 && hdr.version != CAP_V2 && hdr.version != CAP_V3) {
            hdr.version = CAP_V3;
            if (copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 1)) return -LINUX_EFAULT;
        }
        return 0;
    }
    int words = 0;
    if (hdr.version == CAP_V1) words = 1;
    else if (hdr.version == CAP_V2 || hdr.version == CAP_V3) words = 2;
    else {
        hdr.version = CAP_V3;
        (void)copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 1);
        return -LINUX_EINVAL;
    }
    if (hdr.pid < 0) return -LINUX_EINVAL;
    if (hdr.pid != 0 && hdr.pid != getpid()) {
        if (kill((pid_t)hdr.pid, 0) < 0) return -LINUX_ESRCH;
    }
    struct { uint32_t effective, permitted, inheritable; } data[2];
    memset(data, 0, sizeof(data));
    data[0].effective   = (uint32_t)(task.cap_effective & 0xffffffffu);
    data[0].permitted   = (uint32_t)(task.cap_permitted & 0xffffffffu);
    data[0].inheritable = (uint32_t)(task.cap_inheritable & 0xffffffffu);
    data[1].effective   = (uint32_t)(task.cap_effective >> 32);
    data[1].permitted   = (uint32_t)(task.cap_permitted >> 32);
    data[1].inheritable = (uint32_t)(task.cap_inheritable >> 32);
    return copy_guest_value(data_addr, data, (size_t)words * sizeof(data[0]), 1);
}

static int64_t guest_capset(uint64_t hdr_addr, uint64_t data_addr) {
    enum { CAP_V1 = 0x19980330u, CAP_V2 = 0x20071026u, CAP_V3 = 0x20080522u };
    struct { uint32_t version; int32_t pid; } hdr;
    if (copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 0)) return -LINUX_EFAULT;
    int words = 0;
    if (hdr.version == CAP_V1) words = 1;
    else if (hdr.version == CAP_V2 || hdr.version == CAP_V3) words = 2;
    else {
        hdr.version = CAP_V3;
        (void)copy_guest_value(hdr_addr, &hdr, sizeof(hdr), 1);
        return -LINUX_EINVAL;
    }
    if (hdr.pid != 0 && hdr.pid != getpid()) return -LINUX_EPERM;
    struct { uint32_t effective, permitted, inheritable; } data[2];
    memset(data, 0, sizeof(data));
    if (copy_guest_value(data_addr, data, (size_t)words * sizeof(data[0]), 0)) return -LINUX_EFAULT;
    uint64_t eff = (uint64_t)data[0].effective | ((uint64_t)data[1].effective << 32);
    uint64_t prm = (uint64_t)data[0].permitted | ((uint64_t)data[1].permitted << 32);
    uint64_t inh = (uint64_t)data[0].inheritable | ((uint64_t)data[1].inheritable << 32);
    // Cannot add bits to permitted beyond current permitted, nor effective beyond new permitted.
    if ((prm & ~task.cap_permitted) || (eff & ~prm)) return -LINUX_EPERM;
    task.cap_effective = eff;
    task.cap_permitted = prm;
    task.cap_inheritable = inh;
    return 0;
}

// futex, its waiters known by tid, so that a signal for one interrupts its wait (darwin_guest_kick).
static int64_t futex_guest(KernelTask *caller, const uint64_t args[6]) {
    DarwinGuestThread *thread = darwin_guest_thread_current();
    uint32_t command = (uint32_t)args[1] & ~(uint32_t)(KERNEL_FUTEX_PRIVATE_FLAG | KERNEL_FUTEX_CLOCK_REALTIME);
    if ((command == KERNEL_FUTEX_WAIT || command == KERNEL_FUTEX_WAIT_BITSET) && kernel_signal_deliverable(caller))
        return -LINUX_EINTR;
    return darwin_futex_tid(task.memory, task.lock, args, thread ? (uint32_t)thread->tid : 0);
}

static int64_t operation(KernelTask *kernel_task, GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SENDMSG || op == GUEST_RECVMSG) {
        const GuestFdResource *resource = guest_fd_get(&task.files, (int)(uint32_t)args[0]);
        if (resource && guest_socket_is_local(*resource)) return darwin_unix_message(&sockets, op, args);
    }
    if (op >= GUEST_SOCKET && op <= GUEST_RECVMSG) return guest_socket_operation(&sockets, op, args);
    int fd = (int)(uint32_t)args[0];
    switch (op) {
    case GUEST_TIMERFD_CREATE: return darwin_timerfd_create(args[0], args[1]);
    case GUEST_TIMERFD_SET: return darwin_timerfd_set(fd, args[1], args[2], args[3]);
    case GUEST_TIMERFD_GET: return darwin_timerfd_get(fd, args[1]);
    case GUEST_GETRANDOM: return guest_random(args);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY:
        return linux_clock_operation(task.memory, op, args, sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP: return guest_clock_nanosleep(args[0], args[1], args[2], args[3]);
    case GUEST_MSYNC: return guest_msync(args[0], args[1], args[2]);
    case GUEST_GETRUSAGE: return guest_getrusage((int32_t)args[0], args[1]);
    case GUEST_CAPGET: return guest_capget(args[0], args[1]);
    case GUEST_CAPSET: return guest_capset(args[0], args[1]);
    case GUEST_FUTEX: return futex_guest(kernel_task, args);
    case GUEST_YIELD:
        exec_host_block();
        pthread_mutex_unlock(task.lock);
        sched_yield();
        pthread_mutex_lock(task.lock);
        exec_host_unblock();
        return 0;
    case GUEST_PIPE: return pipe_guest(args[0], args[1]);
    case GUEST_MMAP: return map_guest(args);
    case GUEST_MADVISE: return guest_madvise(args[0], args[1], args[2]);
    case GUEST_MINCORE: return guest_mincore(args[0], args[1], args[2]);
    case GUEST_MPROTECT:
        if (guest_jit_overlaps(args[0], args[1])) return -13;
        return change_guest_memory(args[0], args[1], args[2], MEMORY_PROTECT, -1, 0);
    case GUEST_MUNMAP:
        if (guest_jit_overlaps(args[0], args[1])) return guest_jit_unmap(task.memory, args[0], args[1]);
        return change_guest_memory(args[0], args[1], 0, MEMORY_UNMAP, -1, 0);
    case GUEST_MREMAP: return mremap_guest(args);
    case GUEST_MEMFD_CREATE: {
        int r = guest_jit_memfd(&task.files, task.memory, args[0], args[1]);
        return r != -LINUX_ENOSYS ? r : memfd_create_guest(args[0], args[1]);
    }
    case GUEST_GETPID: return getpid();
    case GUEST_GETPPID:
        if (!task.in_instance) return getpid() == task.initial_pid ? 1 : getppid();
        return job_call((JobRequest){.operation = JOB_GET_PARENT}, -1, NULL);
    case GUEST_SETPGID: case GUEST_GETPGID: case GUEST_GETSID: case GUEST_SETSID: {
        if (!task.in_instance) return -38;
        enum GuestJobOperation operation = op == GUEST_SETPGID ? JOB_SET_GROUP :
            op == GUEST_GETPGID ? JOB_GET_GROUP : op == GUEST_GETSID ? JOB_GET_SESSION : JOB_SET_SESSION;
        return job_call((JobRequest){.operation = operation, .target = fd, .argument = (int32_t)args[1]}, -1, NULL);
    }
    case GUEST_BRK: return (int64_t)task.brk;
    case GUEST_FORK: {
        int fork_like = (args[0] == 17 && !args[1]) || args[0] == 0x4111 || args[0] == 0x4011;
        if (!fork_like) return -38; // fork or musl posix_spawn vfork-clone with SIGCHLD
        return fork_guest();
    }
    case GUEST_EXECVE: return exec_guest(args);
    case GUEST_WAIT: return wait_guest(fd, args[1], args[2], args[3]);
    case GUEST_ITIMER: {
        int is_set = (int)args[0];
        int which = (int)(int32_t)args[1];
        if (which < 0 || which > 2) return -LINUX_EINVAL;
        int dwhich = which == 0 ? ITIMER_REAL : (which == 1 ? ITIMER_VIRTUAL : ITIMER_PROF);
        struct itimerval cur = {0}, next = {0};
        if (is_set) {
            int64_t in[4] = {0};
            if (args[2] && copy_guest_value(args[2], in, sizeof(in), 0)) return -LINUX_EFAULT;
            if (in[0] < 0 || in[1] < 0 || in[1] >= 1000000 || in[2] < 0 || in[3] < 0 || in[3] >= 1000000)
                return -LINUX_EINVAL;
            next.it_interval.tv_sec = (time_t)in[0];
            next.it_interval.tv_usec = (suseconds_t)in[1];
            next.it_value.tv_sec = (time_t)in[2];
            next.it_value.tv_usec = (suseconds_t)in[3];
            if (setitimer(dwhich, &next, args[3] ? &cur : NULL) < 0)
                return -darwin_linux_errno(errno);
            if (args[3]) {
                int64_t out[4] = {cur.it_interval.tv_sec, cur.it_interval.tv_usec,
                                  cur.it_value.tv_sec, cur.it_value.tv_usec};
                if (copy_guest_value(args[3], out, sizeof(out), 1)) return -LINUX_EFAULT;
            }
            return 0;
        } else {
            if (getitimer(dwhich, &cur) < 0) return -darwin_linux_errno(errno);
            int64_t out[4] = {cur.it_interval.tv_sec, cur.it_interval.tv_usec,
                              cur.it_value.tv_sec, cur.it_value.tv_usec};
            return copy_guest_value(args[2], out, sizeof(out), 1);
        }
    }
    case GUEST_RLIMIT: {
        int32_t pid = (int32_t)args[0];
        uint32_t res = (uint32_t)args[1];
        if (pid && pid != getpid()) return -LINUX_EPERM;
        if (res >= 16) return -LINUX_EINVAL;
        if (args[3]) {
            if (copy_guest_value(args[3], task.rlimits[res], sizeof(task.rlimits[res]), 1))
                return -LINUX_EFAULT;
        }
        if (args[2]) {
            uint64_t lim[2];
            if (copy_guest_value(args[2], lim, sizeof(lim), 0)) return -LINUX_EFAULT;
            if (lim[0] > lim[1]) return -LINUX_EINVAL;
            if (lim[1] > task.rlimits[res][1] && guest_effective_uid() != 0u) return -LINUX_EPERM;
            task.rlimits[res][0] = lim[0];
            task.rlimits[res][1] = lim[1];
            if (res == 7) { // RLIMIT_NOFILE
                int cap = lim[0] >= GUEST_FD_LIMIT ? GUEST_FD_LIMIT : (int)lim[0];
                guest_fd_set_limit(&task.files, cap);
            }
        }
        return 0;
    }
    case GUEST_SYSV_IPC: {
        KernelSysvIpcHost shost = {
            .memory = task.memory,
            .open_backing = sysv_open_backing,
            .unlock = sysv_unlock,
            .lock = sysv_lock,
            .map_add = sysv_map_add,
            .map_remove = sysv_map_remove,
        };
        return kernel_sysvipc_op(&shost, args[0], args + 1);
    }
    default: return -38;
    }
}

const GuestHost darwin_guest_host = {
    .files = &task.files, .kernel_files = &task.kernel_files, .operation = operation, .events = &darwin_fd_events,
};
