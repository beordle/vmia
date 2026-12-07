#include "core/net/egress.h"
// The macOS worker's guest process (darwin_guest.h): its signals, threads, memory and processes.
//
// Its files are on the mount table (core/fd/files.h), and core/ answers their system calls
// (core/fd/sys_file.h): the launcher's host directories are proxy file systems (proxy_fs.h), the
// kernel's /proc, /dev and /sys are mounted over them, and the host's files are guest open files
// (darwin_file.h).

#include "darwin_guest.h"
#include "checkpoint_memory.h"
#include "darwin_file.h"
#include "guest_futex.h"
#include "guest_services.h"
#include "instance_jobs.h"
#include "instance_shared.h"
#include "proxy_fs.h"
#include "unix_message.h"
#include "../posix/host_events.h"
#include "../../abi/guest_abi.h"
#include "../../core/errno_map.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/exec_hooks.h"
#include "core/event/futex.h"
#include "../../core/host_sync.h"
#include "core/mm/mm.h"
#include "core/task/signalfd.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/vfork.h"
#include "core/net/socket.h"
#include "core/ipc/sysvipc.h"
#include "../../core/fs/builtin.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <sys/event.h>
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
    LINUX_MAP_DENYWRITE = 0x0800, LINUX_MAP_EXECUTABLE = 0x1000,
    LINUX_MAP_NORESERVE = 0x4000, LINUX_MAP_STACK = 0x20000,
};

static KernelProcess process;

// A host child of this worker: a guest process of the instance (`guest`, whose record has
// `identity`) that runs in native process `host`. The table owns its wait status: the supervisor
// watches its end and the guest parent's worker imports it (instance_shared.c). This worker only
// disposes of the native zombie and reports the child's stops and continues, which only the
// native parent sees (collect_child_jobs).
typedef struct DarwinHostChild {
    struct DarwinHostChild *next;
    pid_t host;
    int32_t guest;
    uint64_t identity;
} DarwinHostChild;

// What the macOS worker still keeps for the process itself; moves into `process` as its system
// calls move into core/ (refactor/02-context.md, 2.2).
static struct {
    GuestMemory *memory;
    GuestFdTable files;
    KernelFiles kernel_files;
    ProxyFs mounts[ROOTFS_MOUNT_COUNT];
    KernelMount devices; // the lower layer of the kernel's /dev (darwin_devices_ops)
    int broker;
    uint64_t brk;
    uint64_t image_base;
    size_t image_size;
    const DarwinGuestEngine *engine;
    pthread_mutex_t *lock;
    DarwinHostChild *host_children;
    int child_events; // the kqueue that watches them, -1 until the first fork
    uint64_t rlimits[16][2];
} task = {.child_events = -1};
static GuestSockets sockets;
static KernelBuiltinMounts vfs;
static KernelLocalInstance shared_instance;

static KernelEgressConfig darwin_egress;

static void clear_egress_setting(volatile char *text) {
    for (; text && *text; ++text) *text = 0;
}

static int configure_egress(Instance *instance) {
    char *setting = getenv("ELFRUN_EGRESS");
    char *proxy = getenv("VMIA_PROXY");
    char *rules = getenv("ELFRUN_DNS");
    if (!setting && !proxy && !rules) return 0;
    if (setting && proxy) {
        fputs("elfrun: set either ELFRUN_EGRESS or VMIA_PROXY\n", stderr);
        return -1;
    }
    // VMIA_PROXY is the desktop app's name for the same setting, which also accepts socks5h://:
    // the core SOCKS5 client sends names to the proxy anyway (fake-ip's, by default).
    if (proxy && !setting && !strncmp(proxy, "socks5h://", 10))
        memmove(proxy + 6, proxy + 7, strlen(proxy + 7) + 1);
    const char *spec = setting ? setting : proxy;
    const char *error = kernel_egress_parse(spec, &darwin_egress);
    clear_egress_setting(setting);
    clear_egress_setting(proxy);
    unsetenv("ELFRUN_EGRESS");
    unsetenv("VMIA_PROXY");

    unsigned line = 0;
    if (!error) error = kernel_egress_set_dns(&darwin_egress, rules, &line);
    unsetenv("ELFRUN_DNS");
    if (!error) error = kernel_egress_attach(&darwin_egress, instance->dns_map);
    if (error) {
        if (line) fprintf(stderr, "elfrun: DNS rule %u: %s\n", line, error);
        else fprintf(stderr, "elfrun: egress: %s\n", error);
        kernel_egress_release(&darwin_egress);
        return -1;
    }
    instance->egress = kernel_egress_of(&darwin_egress);
    return 0;
}

static int64_t unix_host_handle(const GuestFdResource *resource) {
    switch (resource->kind) {
    case GUEST_FILE_SOCKET: return guest_socket_export_native(*resource);
    case GUEST_FILE_NATIVE: case GUEST_FILE_STREAM: case GUEST_FILE_PTY_SLAVE:
        return (int64_t)resource->handle;
    default: return -1;
    }
}

static int open_held_handle(Instance *instance, int64_t handle, uint64_t flags, GuestFdResource *out) {
    (void)instance;
    int fd = (int)handle;
    struct stat info;
    if (fstat(fd, &info)) {
        int error = errno;
        close(fd);
        return -darwin_linux_errno(error);
    }
    if (S_ISSOCK(info.st_mode)) return guest_socket_wrap_native(&sockets, (uintptr_t)fd, (unsigned)flags, out);
    if (S_ISREG(info.st_mode)) return darwin_native_file(fd, out);
    if (S_ISFIFO(info.st_mode)) return darwin_stream_file(fd, out);
    if (S_ISCHR(info.st_mode)) return darwin_character_file(fd, out);
    close(fd);
    return -LINUX_EOPNOTSUPP;
}

static int darwin_vfs_random(void *buf, size_t len) {
    arc4random_buf(buf, len);
    return 0;
}

static int64_t darwin_vfs_pid(void) { return process.pid; }
static int64_t darwin_vfs_ppid(void) {
    int32_t parent = kernel_ptable_parent(kernel_process_table(&process), process.pid);
    return parent > 0 ? parent : 0;
}

static void unlock_sockets(void) {
    exec_host_block(task.memory);
    pthread_mutex_unlock(task.lock);
}
static void lock_sockets(void) {
    pthread_mutex_lock(task.lock);
    exec_host_unblock(task.memory);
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

int32_t darwin_guest_thread_id(const KernelTask *thread) {
    KernelProcessTable *table = kernel_process_table(&process);
    int32_t tid = kernel_ptable_add_thread(table, process.pid, 0);
    if (tid < 0) return tid;
    int error = kernel_ptable_set_cred(table, tid, kernel_task_cred(thread));
    if (error) kernel_ptable_remove_thread(table, tid);
    return error ? error : tid;
}

void darwin_guest_thread_attach(DarwinGuestThread *thread, pthread_t host) {
    thread->host = host;
    atomic_store_explicit(&thread->kicked, 0, memory_order_relaxed);
    pthread_mutex_lock(&threads_lock);
    thread->next = threads;
    threads = thread;
    thread->task.tid = thread->tid;
    kernel_task_link(&thread->task);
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
    kernel_task_unlink(&thread->task);
    kernel_seccomp_clear(&thread->task);
    kernel_ptable_remove_thread(kernel_process_table(&process), thread->tid);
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
        int32_t guest = kernel_ptable_pid_of_host(kernel_process_table(&process), info->si_pid);
        if (guest) record.ssi_pid = (uint32_t)guest;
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
    // A host child's own SIGCHLD: the table sends the guest parent the child's (darwin_guest.c,
    // "Host children").
    if (host == SIGCHLD && info->si_code > 0 && info->si_code < SI_USER) return;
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
    exec_host_block(task.memory);
    pthread_mutex_unlock(task.lock);
    int result = __ulock_wait2(UL_COMPARE_AND_WAIT, &waiting->signal_events, seen,
                               timeout_ns ? (uint64_t)*timeout_ns : 0, 0);
    int error = errno;
    pthread_mutex_lock(task.lock);
    exec_host_unblock(task.memory);
    if (timeout_ns) *timeout_ns -= kernel_clock_monotonic_ns() - start;
    return result < 0 && error == ETIMEDOUT ? -LINUX_ETIMEDOUT : 0;
}

static void signal_posted(KernelProcess *posted) {
    __ulock_wake(UL_COMPARE_AND_WAIT | ULF_WAKE_ALL, &posted->signal_events, 0);
}

// The thread a child's signal `signo` falls back to (kernel_signal_post_child): one that blocks it,
// else the running one. Under threads_lock.
static KernelTask *child_signal_recipient(uint32_t signo) {
    uint64_t bit = UINT64_C(1) << (signo - 1);
    for (DarwinGuestThread *thread = threads; thread; thread = thread->next)
        if (kernel_vfork_thread_mask(&thread->task, &process) & bit) return &thread->task;
    return current_thread ? &current_thread->task : NULL;
}

static void route_signal(int signal, HostSignalRoute route) {
    int host = darwin_linux_to_darwin_sig(signal);
    if (!host || (engine_signals() & 1u << (host - 1))) return;
    // No SA_RESTART: a host call the signal interrupts fails with EINTR, and the kernel decides
    // whether the guest's call does too. The worker's kicks come as SIGURG: it stays caught.
    struct sigaction action = {.sa_sigaction = catch_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigfillset(&action.sa_mask);
    // Nor SIGCHLD: ignored, XNU would reap the host children itself (collect_host_children).
    if (route == HOST_SIGNAL_IGNORE && host != SIGURG && host != SIGCHLD)
        action = (struct sigaction){.sa_handler = SIG_IGN};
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

static void interrupt_task(KernelTask *target) { darwin_guest_kick((DarwinGuestThread *)target); }

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = interrupt_task};
static const HostProc host_proc = {.route_signal = route_signal, .default_action = default_action};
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
            process.actions[signal - 1].handler = KERNEL_SIG_IGN;
    }
}

// A fork child: the thread that forked is the process's only one, and nothing is pending.
static void signals_after_fork(int32_t guest, int exec_handoff, uint64_t flags) {
    process.pid = guest;
    // The relay may have held these as the parent forked.
    atomic_store_explicit(&process.signalfds_lock, 0, memory_order_relaxed);
    pthread_mutex_init(&threads_lock, NULL);
    threads = current_thread;
    if (current_thread) {
        current_thread->next = NULL;
        current_thread->host = pthread_self();
        current_thread->task.tid = current_thread->tid = process.pid;
        kernel_cred_adopt(&current_thread->task);
        atomic_store_explicit(&current_thread->kicked, 0, memory_order_relaxed);
        if (!exec_handoff) kernel_signal_on_fork(&current_thread->task, flags);
        kernel_seccomp_after_fork(&process, &current_thread->task);
        kernel_task_alone(&current_thread->task);
    }
    if (flags & KERNEL_CLONE_CLEAR_SIGHAND) kernel_signal_route_all(&process);
    if (start_relay()) _exit(125);
    kernel_wake_set_receiver(&shared_instance.wake, kernel_signal_relay, &process);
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

void darwin_guest_on_exec(const KernelExec *program) {
    kernel_process_exec(kernel_current, program);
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

static int local_socket_inode(enum GuestLocalOperation op, int socket, const char *path, uint64_t dev, uint64_t ino) {
    char key[34];
    snprintf(key, sizeof(key), "%016llx:%016llx", (unsigned long long)dev, (unsigned long long)ino);
    RootfsRequest request = {.query = op == GUEST_LOCAL_BIND ? ROOTFS_SOCKET_BIND_INODE : ROOTFS_SOCKET_CONNECT_INODE,
                             .paths = {path, key}, .socket = socket, .nodes = {{-1, 0}, {-1, 0}}};
    RootfsReply reply;
    int file;
    int error = rootfs_call(task.broker, &request, &reply, &file);
    if (file >= 0) close(file);
    return error;
}

static int pipe_guest(GuestFdTable *files, uint64_t address, uint64_t flags) {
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
    int error = darwin_pipe_files(pipes, ends);
    if (error) return error;
    unsigned descriptor_flags = flags & LINUX_O_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    fds[0] = guest_fd_add(files, ends[0], descriptor_flags);
    if (fds[0] < 0) {
        guest_resource_close(ends[1]);
        return fds[0];
    }
    fds[1] = guest_fd_add(files, ends[1], descriptor_flags);
    if (fds[1] < 0) {
        guest_fd_close(files, fds[0]);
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

// execve: the program read through the mount table, with its interpreter (core/task/program.h), and
// loaded by the engine's exec, which replaces the old program only once everything else is done.
static int64_t fork_inline_exec(KernelTask *caller, KernelFiles *files, int *ready);

static int64_t exec_guest(KernelTask *caller, const uint64_t args[6]) {
    KernelProgram program = {0};
    KernelFiles *files = caller->syscall_host->kernel_files;
    int64_t result = kernel_exec_copy(files, task.memory, args[0], args[1], args[2], &program.exec);
    if (!result) result = kernel_program_prepare(files, process.machine, &program);
    if (!result && task.engine->check && task.engine->check(&program)) result = -LINUX_ENOEXEC;
    int ready = -1;
    if (!result && kernel_vfork_active(caller->process)) result = fork_inline_exec(caller, files, &ready);
    if (!result) result = task.engine->exec(&program);
    if (!result) darwin_guest_show_program(&program);
    kernel_program_release(&program);
    if (ready >= 0) {
        // A native child was committed. A failure replacing its mappings ends
        // that child, while EOF releases the parent's suspended vfork call.
        if (result) _exit(126);
        char installed = 1;
        send(ready, &installed, sizeof(installed), MSG_NOSIGNAL);
        close(ready);
    }
    return result;
}

int darwin_guest_first_program(size_t argc, char *const argv[], size_t envc, char *const envp[],
                               KernelProgram *program) {
    *program = (KernelProgram){0};
    int error = kernel_exec_open(&task.kernel_files, argv[0], argc, argv, envc, envp, &program->exec);
    return error ? error : kernel_program_prepare(&task.kernel_files, process.machine, program);
}

void darwin_guest_show_program(const KernelProgram *program) {
    kernel_program_show(&vfs, program);
    kernel_process_show(&process, &program->exec);
}

// The guest's mount table: the launcher's host directories, the kernel's file systems over them,
// and the lower layers below / (the default /etc files) and /dev (darwin_devices_ops).
static int mount_file_systems(void) {
    KernelFiles *files = &task.kernel_files;
    if (kernel_files_init(files, &task.files, process.machine, &darwin_io_hooks)) return -1;
    if (proxy_fs_mount(task.mounts, task.broker, files)) return -1;
    unsigned builtins = KERNEL_BUILTIN_PROC | KERNEL_BUILTIN_DEV | KERNEL_BUILTIN_SYS | KERNEL_BUILTIN_TRACE;
    KernelPath udev;
    if (!kernel_path_resolve(files, KERNEL_AT_FDCWD, "/run/udev", 0, &udev)) {
        kernel_path_release(&udev);
        builtins |= KERNEL_BUILTIN_UDEV;
    }
    kernel_builtin_init(&vfs, process.machine, builtins,
                        task.memory, &task.files, darwin_vfs_random, darwin_vfs_pid, darwin_vfs_ppid);
    if (kernel_builtin_join(&vfs, process.instance)) return -1;
    vfs.proc.instance = process.instance;
    if (darwin_serial_devices(&vfs.dev.serial)) return -1;
    // Fork inherits these wrappers before the host assigns a child pid. Keeping the description
    // from open also lets the instance reap it after an abrupt exit.
    vfs.shm.track_regular_opens = 1;
    vfs.proc.describe_host_fd = darwin_file_describe;
    if (kernel_builtin_mount(&vfs, files)) return -1;
    // The table is complete, so its entries stay where they are.
    const char *rest;
    KernelMount *root = (KernelMount *)kernel_files_find_mount(files, "/", &rest);
    task.devices = (KernelMount){.prefix = "/dev", .ops = &darwin_devices_ops, .fs = root};
    for (unsigned i = 0; i < files->fs->mount_count; ++i) {
        KernelMount *mount = &files->fs->mounts[i];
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
        int error = darwin_checkpoint_memory_active() ? darwin_standard_file(fd, &stream) : darwin_stream_file(fd, &stream);
        if (error || guest_fd_install(&task.files, fd, stream, 0) < 0) return -1;
    }
    return 0;
}

static void process_lock_take(void *context) { pthread_mutex_lock(context); }
static void process_unlock(void *context) { pthread_mutex_unlock(context); }

int darwin_guest_init(GuestMemory *memory, int broker, const DarwinGuestEngine *engine,
                      pthread_mutex_t *process_lock, int restoring) {
    process = (KernelProcess){.machine = engine->machine, .abi = engine->abi, .host = &host_system,
                              .memory = memory};
    task.memory = memory;
    task.broker = broker;
    task.engine = engine;
    task.lock = process_lock;
    // The process lock, which a thread that runs no system call takes as a tracked lock
    // (kernel_lock_host): a checkpoint's control thread, the relay of the instance's doorbell.
    static KernelBlockHooks hooks;
    hooks = (KernelBlockHooks){.unlock_before_sleep = process_unlock, .lock_after_sleep = process_lock_take,
                               .ctx = process_lock};
    kernel_locks_init(&process.locks, KERNEL_LOCKS_HOST);
    process.locks.host = &hooks;
    // The worker attached its bootstrap thread before choosing the guest identity.
    if (current_thread) kernel_task_alone(&current_thread->task);
    for (size_t i = 0; i < 16; ++i)
        task.rlimits[i][0] = task.rlimits[i][1] = UINT64_MAX;
    task.rlimits[3][0] = memory->stack.size;
    task.rlimits[7][0] = task.rlimits[7][1] = GUEST_FD_LIMIT;
    guest_fd_table_init(&task.files);
    if (darwin_instance_shared_attach(&shared_instance, broker)) return -1;
    shared_instance.unix_sockets.block = &darwin_io_hooks;
    process.instance = &shared_instance.instance;
    process.pid = shared_instance.processes.self;
    if (current_thread) {
        current_thread->task.tid = process.pid;
        kernel_cred_start(&current_thread->task);
    }
    memory->objects = process.instance->objects;
    process.instance->unix_host_handle = unix_host_handle;
    process.instance->open_handle = open_held_handle;
    // The instance shares open socket descriptions. Addresses still use host loopback.
    process.instance->loopback = NULL;
    if (!restoring) kernel_wake_service_arm(&shared_instance.wake, 1);
    if (configure_egress(process.instance)) return -1;
    inherit_ignored_signals();
    kernel_process_sigchld_changed(&process);
    kernel_signal_route_all(&process);
    if (start_relay()) return -1;
    // What other processes send it waits in the table, for the doorbell's relay to take.
    kernel_wake_set_receiver(&shared_instance.wake, kernel_signal_relay, &process);
    sockets = (GuestSockets){.memory = memory, .files = &task.files, .unlock = unlock_sockets, .lock = lock_sockets,
                             .local_path = local_socket_path, .local_inode = local_socket_inode,
                             .kernel_files = &task.kernel_files};
    host_events_init_with_fd(&task.files, &darwin_io_hooks, darwin_file_poll_fd);
    darwin_files_init(&(DarwinFileHost){.table = &task.files, .block = &darwin_io_hooks, .broker = broker,
                                        .broken_pipe = broken_pipe});
    return mount_file_systems() || (!restoring && install_standard_streams()) ? -1 : 0;
}

typedef struct SnapshotMapping {
    struct SnapshotMapping *next;
    KernelObjectId object;
    char path[];
} SnapshotMapping;

static SnapshotMapping *snapshot_mappings;

static void remember_snapshot_mapping(const GuestFdResource *file, KernelObjectId object) {
    if (!kernel_object_valid(object)) return;
    SnapshotMapping **entry = &snapshot_mappings;
    while (*entry) {
        SnapshotMapping *mapping = *entry;
        if (kernel_object_same(mapping->object, object)) return;
        if (!kernel_object_live(task.memory->objects, mapping->object)) {
            *entry = mapping->next;
            free(mapping);
        } else {
            entry = &mapping->next;
        }
    }
    char path[KERNEL_PATH_MAX];
    if (kernel_files_describe_file(&task.kernel_files, file, path, sizeof(path))) return;
    size_t length = strlen(path) + 1;
    SnapshotMapping *mapping = malloc(sizeof(*mapping) + length);
    if (!mapping) return;
    *mapping = (SnapshotMapping){.next = snapshot_mappings, .object = object};
    memcpy(mapping->path, path, length);
    snapshot_mappings = mapping;
}

static int checkpoint_mapped_file(void *host, const GuestRegion *region, char *path, size_t cap, KernelStat *status) {
    (void)host;
    const SnapshotMapping *mapping = snapshot_mappings;
    while (mapping && !kernel_object_same(mapping->object, region->object)) mapping = mapping->next;
    if (!mapping) return -LINUX_ENOTSUP;
    size_t length = strlen(mapping->path) + 1;
    if (length > cap) return -LINUX_ENAMETOOLONG;
    if (!(region->permissions & GUEST_SHARED_NO_WRITE) &&
        msync((void *)(uintptr_t)region->start.value, region->size, MS_SYNC))
        return -darwin_linux_errno(errno);
    GuestFileDescription *description;
    int error = kernel_files_open(&task.kernel_files, mapping->path, KOPEN_RDONLY | KOPEN_NONBLOCK, &description);
    if (error) return error;
    const GuestFdResource *file = guest_file_resource(description);
    KernelObjectKey key;
    error = kernel_object_key(task.memory->objects, region->object, &key);
    if (!error) error = file->ops->stat ? file->ops->stat(file->metadata, status) : -LINUX_ENOTSUP;
    guest_file_release(description);
    if (error) return error;
    if (key.kind != KERNEL_OBJECT_HOST_FILE || key.key[0] != status->dev || key.key[1] != status->ino)
        return -LINUX_ESTALE;
    memcpy(path, mapping->path, length);
    return 0;
}

static int64_t checkpoint_mapping_handle(const GuestFdResource *file, KernelObjectId object) {
    int fd = darwin_file_mappable(file);
    if (fd < 0) return -LINUX_ENODEV;
    remember_snapshot_mapping(file, object);
    return fd;
}

static int restore_sysv_checkpoint(SnapshotReader *in, const MmSpace *space);

void darwin_guest_checkpoint_save(KernelSnapshotSave *save) {
    save->process = &process;
    save->files = &task.kernel_files;
    save->proc = &vfs.proc;
    save->brk_start = task.image_base + task.image_size;
    save->brk = task.brk;
    save->mapped_file = checkpoint_mapped_file;
    save->save_sysv = kernel_sysvipc_snapshot_save;
    save->sysv_source = kernel_sysvipc_snapshot_source;
}

void darwin_guest_checkpoint_restore(KernelSnapshotRestore *restore) {
    restore->process = &process;
    restore->files = &task.kernel_files;
    restore->proc = &vfs.proc;
    restore->block = &darwin_io_hooks;
    restore->host_kinds = darwin_snapshot_files(&restore->host_kind_count);
    restore->mapped_file_handle = checkpoint_mapping_handle;
    restore->restore_sysv = restore_sysv_checkpoint;
    restore->sysv_source = kernel_sysvipc_snapshot_source;
    restore->epolls = host_events_registry();
    restore->required_pid = process.pid;
    restore->process_host = getpid();
}

int darwin_guest_checkpoint_restored(void) {
    kernel_wake_service_arm(&shared_instance.wake, 1);
    return (int)job_call((JobRequest){.operation = JOB_CHECKPOINT_RESTORED}, -1, NULL);
}

void darwin_guest_checkpoint_rejected(void) {
    (void)job_call((JobRequest){.operation = JOB_CHECKPOINT_REJECTED}, -1, NULL);
}

// ---- Host children ------------------------------------------------------------------------------
//
// Each guest process this worker forks is a native child of it, and a process of the instance's
// table like any other: core waits for it (kernel_wait4), the supervisor watches its native end
// and the guest parent's worker imports it into the table (darwin_instance_shared_import). What
// is left here is what only the native parent can do: dispose of the native zombie, and see the
// child's native stops and continues.

static void forget_host_child(DarwinHostChild **entry) {
    DarwinHostChild *child = *entry;
    *entry = child->next;
    free(child);
}

// The host children whose native end the kqueue reported: their zombies go. Under the process lock.
static void collect_host_children(void) {
    if (task.child_events < 0) return;
    struct kevent events[16];
    const struct timespec now = {0};
    int count;
    do {
        count = kevent(task.child_events, NULL, 0, events, 16, &now);
        for (int index = 0; index < count; ++index) {
            pid_t host = (pid_t)events[index].ident;
            DarwinHostChild **entry = &task.host_children;
            while (*entry && (*entry)->host != host) entry = &(*entry)->next;
            if (!*entry) continue;
            while (waitpid(host, NULL, 0) < 0 && errno == EINTR) {}
            forget_host_child(entry);
        }
    } while (count > 0 || (count < 0 && errno == EINTR));
}

// XNU's waitid reports a host child's stops and continues to its native parent alone: the table
// hears of them from here (kernel_ptable_observe_child_job, which checks the record is still that
// child's). Under the process lock.
static void collect_child_jobs(void) {
    for (DarwinHostChild *child = task.host_children; child; child = child->next) {
        for (;;) {
            siginfo_t event = {0};
            int result = waitid(P_PID, (id_t)child->host, &event, WSTOPPED | WCONTINUED | WNOHANG);
            if (result && errno == EINTR) continue;
            if (result) break;
            if (event.si_code == CLD_STOPPED) {
                kernel_ptable_observe_child_job(&shared_instance.processes, child->guest, child->identity,
                                                darwin_darwin_to_linux_sig(event.si_status));
            } else if (event.si_code == CLD_CONTINUED) {
                // XNU can omit si_pid for this event. The P_PID filter supplies it.
                kernel_ptable_observe_child_job(&shared_instance.processes, child->guest, child->identity, 0);
            } else {
                break;
            }
        }
    }
}

// The SIGCHLD the table published for this process (KernelProcessTableHost.receive). Under the
// process lock.
static void receive_child_signals(void) {
    enum { LINUX_SIGCHLD = 17 };
    pthread_mutex_lock(&threads_lock);
    kernel_signal_receive_children(&shared_instance.processes, &process, child_signal_recipient(LINUX_SIGCHLD));
    pthread_mutex_unlock(&threads_lock);
}

void darwin_guest_collect_children(void) {
    collect_host_children();
    collect_child_jobs();
    darwin_instance_shared_import(&shared_instance);
}

void darwin_guest_receive_child_signals(void) { receive_child_signals(); }

void darwin_guest_service_children(void) {
    pthread_mutex_lock(task.lock);
    darwin_guest_collect_children();
    receive_child_signals();
    pthread_mutex_unlock(task.lock);
}

int darwin_guest_wait_children(KernelTask *waiter, _Atomic uint32_t *events, uint32_t seen) {
    // The relay imports an end the supervisor saw and wakes the word (notify), and a signal for
    // `waiter` kicks it, which ends the host wait: the timeout only bounds a missed wake.
    enum { RECHECK_MS = 100 };
    // A guest thread sleeps without the process lock it holds for its system call; a worker
    // thread of its own (a relay) holds none.
    int held = current_thread != NULL;
    int result = 0;
    if (held) unlock_sockets();
    while (atomic_load(events) == seen) {
        if (waiter && kernel_signal_deliverable(waiter)) {
            result = -LINUX_EINTR;
            break;
        }
        darwin_instance_wait_word(events, seen, RECHECK_MS);
        if (!waiter) break;
    }
    if (held) lock_sockets();
    return result;
}

void darwin_guest_after_fork_ready(void) {
    kernel_wake_service_arm(&shared_instance.wake, 1);
}

static void *relay_child_events(void *argument) {
    struct pollfd ready = {.fd = (int)(intptr_t)argument, .events = POLLIN};
    for (;;) {
        int count = poll(&ready, 1, -1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 || !(ready.revents & POLLIN)) return NULL;
        pthread_mutex_lock(task.lock);
        collect_host_children();
        pthread_mutex_unlock(task.lock);
    }
}

// Watches host child `host`, guest process `guest` with record `identity`, for its native end.
// Under the process lock.
static int watch_host_child(pid_t host, int32_t guest, uint64_t identity) {
    if (task.child_events < 0) {
        int fd = kqueue();
        if (fd < 0) return -darwin_linux_errno(errno);
        if (fcntl(fd, F_SETFD, FD_CLOEXEC)) {
            int error = errno;
            close(fd);
            return -darwin_linux_errno(error);
        }
        pthread_t relay;
        int error = darwin_guest_create_host_thread(&relay, relay_child_events, (void *)(intptr_t)fd);
        if (error) {
            close(fd);
            return -darwin_linux_errno(error);
        }
        pthread_detach(relay);
        task.child_events = fd;
    }
    DarwinHostChild *child = malloc(sizeof(*child));
    if (!child) return -LINUX_ENOMEM;
    struct kevent change;
    EV_SET(&change, (uintptr_t)host, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
    if (kevent(task.child_events, &change, 1, NULL, 0, NULL)) {
        int error = errno;
        free(child);
        return -darwin_linux_errno(error);
    }
    *child = (DarwinHostChild){.next = task.host_children, .host = host, .guest = guest, .identity = identity};
    task.host_children = child;
    return 0;
}

// fork, with every host signal blocked around it (`*mask` the mask before; the child restores it
// once it is set up) and the engine's state made one a fork can copy. In the child, the kqueue
// and the watches are the parent's: it has no host children.
static pid_t fork_host_child(sigset_t *mask) {
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, mask);
    if (task.engine->before_fork) task.engine->before_fork();
    pid_t pid = fork();
    int error = errno;
    if (task.engine->after_fork) task.engine->after_fork(!pid);
    if (!pid) {
        task.child_events = -1;
        while (task.host_children) forget_host_child(&task.host_children);
    } else {
        pthread_sigmask(SIG_SETMASK, mask, NULL);
    }
    errno = error;
    return pid;
}

static int copy_guest_rusage(uint64_t address, const struct rusage *ru) {
    int64_t usage[18] = {
        ru->ru_utime.tv_sec, ru->ru_utime.tv_usec,
        ru->ru_stime.tv_sec, ru->ru_stime.tv_usec,
        ru->ru_maxrss / 1024, ru->ru_ixrss, ru->ru_idrss, ru->ru_isrss,
        ru->ru_minflt, ru->ru_majflt, ru->ru_nswap,
        ru->ru_inblock, ru->ru_oublock, ru->ru_msgsnd, ru->ru_msgrcv,
        ru->ru_nsignals, ru->ru_nvcsw, ru->ru_nivcsw,
    };
    return guest_copy_out(task.memory, address, usage, sizeof(usage)) ? -LINUX_EFAULT : 0;
}

static uint64_t usage_ns(struct timeval time) {
    return (uint64_t)time.tv_sec * UINT64_C(1000000000) + (uint64_t)time.tv_usec * 1000;
}

static struct timeval usage_time(uint64_t ns) {
    return (struct timeval){.tv_sec = (time_t)(ns / 1000000000), .tv_usec = (suseconds_t)(ns / 1000 % 1000000)};
}

static int copy_guest_value(uint64_t address, void *value, size_t size, int writing) {
    if (guest_memory_prefix(task.memory, (GuestAddress){address}, size, writing ? GUEST_WRITE : GUEST_READ) != size)
        return -14;
    void *guest = guest_memory_data(task.memory, address);
    if (writing) memcpy(guest, value, size);
    else memcpy(value, guest, size);
    return 0;
}

// The engine runs guest code only from translations (fixed_native.c): executable guest memory is
// data it reads.
static int darwin_protection(uint64_t protection) {
    int result = 0;
    if (protection & 5) result |= PROT_READ;
    if (protection & 2) result |= PROT_WRITE;
    return result;
}

static unsigned guest_permissions(uint64_t protection) {
    return ((protection & 1) ? GUEST_READ : 0) | ((protection & 2) ? GUEST_WRITE : 0) |
           ((protection & 4) ? GUEST_EXEC : 0);
}

static int can_protect(uint64_t protection) { return !(protection & ~UINT64_C(7)); }

enum MemoryChange { MEMORY_PROTECT, MEMORY_UNMAP, MEMORY_REPLACE, MEMORY_REPLACE_SHARED };

typedef struct {
    int fd;
    uint64_t offset;
    KernelObjectId object;
    unsigned restrictions;
} DarwinMapping;

static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   const DarwinMapping *mapping);

static int64_t checkpoint_map(void *space, const uint64_t args[6], const MmSource *source) {
    return mm_map(space, args, source);
}

static int64_t map_checkpoint_guest(const uint64_t args[6]) {
    MmSpace space = darwin_checkpoint_memory_space(task.memory);
    if (args[3] & LINUX_MAP_ANONYMOUS) return mm_map(&space, args, NULL);
    const GuestFdResource *resource = guest_fd_get(&task.files, (int)(uint32_t)args[4]);
    if (!resource) return -LINUX_EBADF;
    if (kernel_tmpfs_is_memfd(resource)) return kernel_tmpfs_memfd_map(resource, args, checkpoint_map, &space);
    int fd = darwin_file_mappable(resource);
    if (fd < 0) return -LINUX_ENODEV;
    struct stat status;
    if (fstat(fd, &status)) return -darwin_linux_errno(errno);
    if (!S_ISREG(status.st_mode)) return -LINUX_ENODEV;
    int mode = fcntl(fd, F_GETFL);
    if (mode < 0) return -darwin_linux_errno(errno);
    if ((mode & O_ACCMODE) == O_WRONLY) return -LINUX_EACCES;
    MmSource source = {.host_file = fd, .writable = (mode & O_ACCMODE) == O_RDWR};
    if ((args[3] & 0x0f) == 2) return mm_map(&space, args, &source);
    if (!source.writable && (args[2] & 2)) return -LINUX_EACCES;
    source.shared_no_write = !source.writable;
    if (task.memory->objects)
        source.object = (KernelObjectKey){.kind = KERNEL_OBJECT_HOST_FILE, .key = {status.st_dev, status.st_ino}};
    int64_t mapped = mm_map(&space, args, &source);
    if (mapped >= 0 && task.memory->objects)
        remember_snapshot_mapping(resource, kernel_object_lookup(task.memory->objects, &source.object));
    return mapped;
}

int darwin_guest_file(int fd) {
    const GuestFdResource *file = guest_fd_get(&task.files, fd);
    return file ? darwin_file_mappable(file) : -1;
}

static int64_t map_guest_backing(void *context, const uint64_t args[6], const MmSource *source) {
    GuestFdTable *files = context;
    DarwinMapping mapping = {.fd = -1};
    size_t mask = task.memory->page_size - 1;
    if (!args[1] || args[1] > SIZE_MAX - mask) return -LINUX_EINVAL;
    uint64_t raw_flags = args[3];
    uint64_t sharing = raw_flags & 3u;
    if (sharing != 1u && sharing != 2u) return -LINUX_EINVAL; // Must be MAP_SHARED(1) or MAP_PRIVATE(2)
    int is_shared = (sharing == 1u);
    int is_fixed = (raw_flags & 0x10u) != 0;
    int is_fixed_noreplace = (raw_flags & 0x100000u) != 0;
    int is_anon = (raw_flags & 0x20u) != 0;
    // Linux ignores these two flags, but glibc still uses MAP_DENYWRITE for ELF segments.
    uint64_t known = 3u | 0x10u | 0x20u | 0x100u | LINUX_MAP_DENYWRITE | LINUX_MAP_EXECUTABLE |
                     0x2000u | LINUX_MAP_NORESERVE | 0x8000u |
                     LINUX_MAP_STACK | 0x100000u;
    if (raw_flags & ~known) return -LINUX_EINVAL;
    if ((is_fixed || is_fixed_noreplace) && ((args[0] & mask) || !args[0])) return -LINUX_EINVAL;
    size_t size = (args[1] + mask) & ~mask;
    if (size > UINT64_MAX - args[0] && (is_fixed || is_fixed_noreplace)) return -LINUX_ENOMEM;
    if (!can_protect(args[2])) return -LINUX_EINVAL;
    if ((args[5] & mask) || args[5] > INT64_MAX) return -LINUX_EINVAL;

    if (!is_anon) {
        const GuestFdResource *res = guest_fd_get(files, (int)(uint32_t)args[4]);
        if (!res) return -LINUX_EBADF;
        mapping.fd = source ? (int)source->host_file : darwin_file_mappable(res);
        mapping.offset = args[5];
        // A file whose bytes are a memory object (a tmpfs file) maps the object, a file of the
        // host's, by what the guest's open file allows.
        int object_access = source ? (source->writable ? O_RDWR : O_RDONLY) : -1;
        if (mapping.fd < 0 && res->ops && res->ops->memory_object && res->ops->get_flags) {
            int64_t handle;
            uint64_t capacity, inode;
            int error = res->ops->memory_object(res->metadata, args[5] + size, &handle, &capacity, &inode);
            if (error) return error;
            mapping.fd = (int)handle;
            object_access = res->ops->get_flags(res->metadata) & O_ACCMODE;
        }
        if (mapping.fd < 0) return -LINUX_ENODEV;
        struct stat info;
        if (fstat(mapping.fd, &info)) return -darwin_linux_errno(errno);
        if (!S_ISREG(info.st_mode)) return -LINUX_ENODEV;
        int acc = fcntl(mapping.fd, F_GETFL);
        if (acc < 0) return -darwin_linux_errno(errno);
        acc &= O_ACCMODE;
        // Linux's O_ACCMODE values are the host's (0, 1, 2).
        if (object_access >= 0) acc = object_access;
        if (acc == O_WRONLY) return -LINUX_EACCES;
        if (is_shared && (args[2] & 2u) && acc == O_RDONLY) return -LINUX_EACCES;
        if (is_shared && (args[2] & 2u)) {
            uint32_t mseals = 0;
            if (!source && !darwin_file_seals(mapping.fd, &mseals) &&
                (mseals & (DARWIN_SEAL_WRITE | DARWIN_SEAL_FUTURE_WRITE)))
                return -LINUX_EPERM;
        }
        if (is_shared && (acc == O_RDONLY || (source && source->shared_no_write)))
            mapping.restrictions = GUEST_SHARED_NO_WRITE;
    }

    if (is_fixed_noreplace && !mm_range_free(task.memory, args[0], size)) return -LINUX_EEXIST;
    if (source && is_shared && task.memory->objects) {
        int error = kernel_object_get(task.memory->objects, &source->object, &mapping.object);
        if (error) return error;
    }
    if (is_fixed || is_fixed_noreplace) {
        enum MemoryChange mc = is_shared ? MEMORY_REPLACE_SHARED : MEMORY_REPLACE;
        int64_t result = change_guest_memory(args[0], size, args[2], mc, &mapping);
        if (result) kernel_objects_unlisted(task.memory, mapping.object);
        return result ? result : (int64_t)args[0];
    }

    int flags = (is_shared ? MAP_SHARED : MAP_PRIVATE) | (is_anon ? MAP_ANON : 0);
    GuestRegion *regions = task.memory->region_count < SIZE_MAX / sizeof(GuestRegion) - 1
        ? realloc(task.memory->regions, (task.memory->region_count + 1) * sizeof(*regions)) : NULL;
    if (!regions) {
        kernel_objects_unlisted(task.memory, mapping.object);
        return -LINUX_ENOMEM;
    }
    task.memory->regions = regions;
    void *hint = is_anon ? (void *)(uintptr_t)args[0] : NULL;
    void *address = darwin_guest_map(hint, size, darwin_protection(args[2]), flags, mapping.fd, (off_t)mapping.offset);
    if (address == MAP_FAILED) {
        int error = errno;
        kernel_objects_unlisted(task.memory, mapping.object);
        return -darwin_linux_errno(error);
    }
    unsigned permissions = guest_permissions(args[2]) | mapping.restrictions |
                           (is_anon ? GUEST_ANONYMOUS : 0) | (is_shared ? GUEST_SHARED : 0);
    regions[task.memory->region_count++] = (GuestRegion){
        .start = {(uintptr_t)address}, .size = size, .permissions = permissions,
        .object = mapping.object, .offset = mapping.offset,
    };
    kernel_object_mapping_added(task.memory, mapping.object, permissions);
    // A new view of a shared object can write code the engine translated from another view.
    if (is_shared) exec_invalidate(task.memory, (uintptr_t)address, size);
    return (intptr_t)address;
}

static int64_t map_guest(GuestFdTable *files, const uint64_t args[6]) {
    const GuestFdResource *resource = args[3] & LINUX_MAP_ANONYMOUS ? NULL :
                                      guest_fd_get(files, (int)(uint32_t)args[4]);
    if (resource && kernel_tmpfs_is_memfd(resource))
        return kernel_tmpfs_memfd_map(resource, args, map_guest_backing, files);
    return map_guest_backing(files, args, NULL);
}

static GuestRegion region_slice(GuestRegion region, uint64_t start, uint64_t size) {
    if (kernel_object_valid(region.object)) region.offset += start - region.start.value;
    region.start.value = start;
    region.size = size;
    return region;
}

static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   const DarwinMapping *mapping) {
    size_t mask = task.memory->page_size - 1;
    if ((start & mask) || size > SIZE_MAX - mask) return -22;
    if (!size) return change == MEMORY_PROTECT ? 0 : -22;
    if (!can_protect(protection)) return -13;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    uint64_t end = start + size;
    if (start < task.image_base + task.image_size && task.image_base < end) {
        if (change != MEMORY_PROTECT) return -22;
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
    for (size_t index = 0; index < count; ++index) {
        GuestRegion region = task.memory->regions[index];
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) {
            updated[used++] = region;
            continue;
        }
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        if (low < from) updated[used++] = region_slice(region, low, from - low);
        if (change == MEMORY_PROTECT) {
            if ((protection & 2) && (region.permissions & GUEST_SHARED_NO_WRITE)) {
                free(updated);
                return -LINUX_EACCES;
            }
            GuestRegion middle = region_slice(region, from, to - from);
            middle.permissions &= ~(GUEST_READ | GUEST_WRITE | GUEST_EXEC);
            middle.permissions |= guest_permissions(protection);
            updated[used++] = middle;
        }
        if (high > to) updated[used++] = region_slice(region, to, high - to);
    }
    unsigned permissions = 0;
    if (is_replace) {
        permissions = guest_permissions(protection) | mapping->restrictions |
                      (mapping->fd < 0 ? GUEST_ANONYMOUS : 0) |
                      (change == MEMORY_REPLACE_SHARED ? GUEST_SHARED : 0);
        updated[used++] = (GuestRegion){.start = {start}, .size = size, .permissions = permissions,
                                        .object = mapping->object, .offset = mapping->offset};
    }
    void *address = guest_memory_data(task.memory, start);
    exec_invalidate(task.memory, start, size);
    int result;
    if (is_replace) {
        int mflags = MAP_FIXED | (change == MEMORY_REPLACE_SHARED ? MAP_SHARED : MAP_PRIVATE) |
                     (mapping->fd < 0 ? MAP_ANON : 0);
        result = darwin_guest_map(address, (size_t)size, darwin_protection(protection), mflags,
                                 mapping->fd, (off_t)mapping->offset) == MAP_FAILED ? -1 : 0;
    } else if (change == MEMORY_UNMAP)
        result = darwin_guest_unmap(address, (size_t)size);
    else
        result = mprotect(address, (size_t)size, darwin_protection(protection));
    if (result) {
        int error = errno;
        free(updated);
        return -darwin_linux_errno(error);
    }
    GuestRegion *old = task.memory->regions;
    task.memory->regions = updated;
    task.memory->region_count = used;
    if (is_replace) kernel_object_mapping_added(task.memory, mapping->object, permissions);
    for (size_t i = 0; change != MEMORY_PROTECT && i < count; ++i)
        if (old[i].start.value < end && old[i].start.value + old[i].size > start)
            kernel_objects_unlisted(task.memory, old[i].object);
    free(old);
    return 0;
}

static int64_t mremap_guest(const uint64_t args[6]) {
    uint64_t old_addr = args[0], old_size = args[1], new_size = args[2], flags = args[3], new_addr = args[4];
    uint64_t a_old = 0, a_new = 0;
    unsigned perms = 0;
    int err = mm_validate_mremap(task.memory, old_addr, old_size, new_size, flags, new_addr,
                                 &a_old, &a_new, &perms);
    if (err) return err;
    if (old_addr < task.image_base + task.image_size && task.image_base < old_addr + a_old)
        return -LINUX_EINVAL;

    unsigned prot = mm_linux_prot_from_perms(perms);
    if (!can_protect(prot)) return -LINUX_EACCES;
    int fixed = (flags & LINUX_MREMAP_FIXED) != 0;

    if (!fixed && a_new == a_old) return (int64_t)old_addr;

    if (!fixed && a_new < a_old) {
        int64_t uerr = change_guest_memory(old_addr + a_new, a_old - a_new, 0, MEMORY_UNMAP, NULL);
        return uerr ? uerr : (int64_t)old_addr;
    }

    if (!fixed && a_new > a_old) {
        uint64_t tail = old_addr + a_old;
        uint64_t grow = a_new - a_old;
        if (!darwin_checkpoint_memory_active() && mm_range_free(task.memory, tail, grow) &&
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
                    (GuestRegion){.start = {tail}, .size = grow, .permissions = guest_permissions(prot) | GUEST_ANONYMOUS};
                return (int64_t)old_addr;
            }
            if (ext != MAP_FAILED) munmap(ext, (size_t)grow);
        }
        if (!(flags & LINUX_MREMAP_MAYMOVE)) return -LINUX_ENOMEM;
    }

    uint64_t copy_len = a_old < a_new ? a_old : a_new;
    void *dest_ptr = MAP_FAILED;
    if (fixed) {
        if (new_addr < task.image_base + task.image_size && task.image_base < new_addr + a_new)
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
            if (rl < new_addr) updated[used++] = (GuestRegion){.start = {rl}, .size = new_addr - rl, .permissions = r.permissions};
            if (rh > d_end) updated[used++] = (GuestRegion){.start = {d_end}, .size = rh - d_end, .permissions = r.permissions};
        }
        exec_invalidate(task.memory, new_addr, a_new);
        dest_ptr = darwin_guest_map((void *)(uintptr_t)new_addr, (size_t)a_new, PROT_READ | PROT_WRITE,
                                   MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
        if (dest_ptr == MAP_FAILED) {
            int e = errno;
            free(updated);
            return -darwin_linux_errno(e);
        }
        mm_copy_readable(task.memory, dest_ptr, old_addr, copy_len);
        if (darwin_protection(prot) != (PROT_READ | PROT_WRITE))
            mprotect(dest_ptr, (size_t)a_new, darwin_protection(prot));
        updated[used++] = (GuestRegion){.start = {new_addr}, .size = a_new, .permissions = guest_permissions(prot) | GUEST_ANONYMOUS};
        free(task.memory->regions);
        task.memory->regions = updated;
        task.memory->region_count = used;
        change_guest_memory(old_addr, a_old, 0, MEMORY_UNMAP, NULL);
        return (int64_t)new_addr;
    }

    if (task.memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -LINUX_ENOMEM;
    GuestRegion *regions = realloc(task.memory->regions, (task.memory->region_count + 1) * sizeof(*regions));
    if (!regions) return -LINUX_ENOMEM;
    task.memory->regions = regions;
    dest_ptr = darwin_guest_map(NULL, (size_t)a_new, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (dest_ptr == MAP_FAILED) return -darwin_linux_errno(errno);
    mm_copy_readable(task.memory, dest_ptr, old_addr, copy_len);
    if (darwin_protection(prot) != (PROT_READ | PROT_WRITE) &&
        mprotect(dest_ptr, (size_t)a_new, darwin_protection(prot))) {
        int e = errno;
        darwin_guest_unmap(dest_ptr, (size_t)a_new);
        return -darwin_linux_errno(e);
    }
    task.memory->regions[task.memory->region_count++] =
        (GuestRegion){.start = {(uintptr_t)dest_ptr}, .size = a_new, .permissions = guest_permissions(prot) | GUEST_ANONYMOUS};
    change_guest_memory(old_addr, a_old, 0, MEMORY_UNMAP, NULL);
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
        int protection = (region.permissions & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
                         (region.permissions & GUEST_WRITE ? PROT_WRITE : 0);
        // The range is private anonymous memory owned by this worker. Replace
        // it with zero-fill pages while preserving its existing access rights.
        exec_invalidate(task.memory, from, to - from);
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

static int64_t guest_nanosleep(uint64_t request, uint64_t remainder) {
    int64_t time[2];
    if (copy_guest_value(request, time, sizeof(time), 0)) return -14;
    if (time[0] < 0 || time[1] < 0 || time[1] >= 1000000000) return -22;
    struct timespec delay = {time[0], time[1]}, left = {0, 0};
    int status, error;
    for (;;) {
        exec_host_block(task.memory);
        pthread_mutex_unlock(task.lock);
        status = nanosleep(&delay, &left);
        error = errno;
        pthread_mutex_lock(task.lock);
        exec_host_unblock(task.memory);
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

static int prepare_fork_poll_descriptions(GuestFdTable *files) {
    // A host fork copies the wrappers. Promote pipe and socket descriptions before copying
    // the wrappers so both processes use the identity that receives the child's hold.
    for (int fd = guest_fd_next(files, 0); fd >= 0; fd = guest_fd_next(files, fd + 1)) {
        const GuestFdResource *file = guest_fd_get(files, fd);
        if (!file || (file->ops != &darwin_file_ops && !guest_socket_resource(*file))) continue;
        KernelObjectId id;
        int error = guest_socket_resource(*file) ? guest_socket_prepare_native_fork(*file)
                                                : file->ops->poll_description(file->metadata, 1, &id);
        if (error < 0) return error;
    }
    return 0;
}

// GUEST_FORK (core/task/sys_task.h): a host fork of this worker as guest process args[5], whose
// record core made with the child's credentials and namespaces (kernel_clone_task); the result is
// the child's host pid, which core records as its host. The parent prepares what the child
// inherits, registers it with the supervisor, which watches its end, and only then lets it go on:
// the child waits for that before it takes the pid (kernel_process_forked).
static int64_t fork_guest(KernelTask *caller, const uint64_t args[6]) {
    uint64_t flags = args[0];
    int32_t pid = (int32_t)args[5];
    KernelProcessTable *table = &shared_instance.processes;
    KernelPidRecord record;
    int64_t result = kernel_ptable_get(table, pid, &record);
    if (!result) result = prepare_fork_poll_descriptions(&task.files);
    if (result) return result;
    int ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ready)) return -darwin_linux_errno(errno);
    sigset_t previous;
    pid_t child = fork_host_child(&previous);
    if (!child) {
        close(ready[1]);
        char byte;
        ssize_t received;
        do { received = read(ready[0], &byte, sizeof(byte)); } while (received < 0 && errno == EINTR);
        close(ready[0]);
        if (received != sizeof(byte)) _exit(125);
        table->lock_host = getpid();
        kernel_local_instance_forked(&shared_instance);
        kernel_process_forked(caller, pid, getpid(), 0);
        kernel_epoll_forked(host_events_registry());
        kernel_files_after_fork(&task.kernel_files, 1);
        darwin_futex_reset_after_fork();
        signals_after_fork(pid, 0, flags);
        kernel_sysvipc_after_fork();
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
        return 0;
    }
    int error = errno;
    close(ready[0]);
    result = child < 0 ? -darwin_linux_errno(error) : 0;
    int files = 0, objects = 0;
    if (!result) files = !(result = kernel_files_fork_prepare(&task.kernel_files, pid, 0));
    if (!result) objects = !(result = kernel_objects_fork(task.memory, pid, 0));
    if (!result) result = kernel_ptable_set_host(table, pid, child, 0);
    if (!result) result = watch_host_child(child, pid, record.identity);
    if (!result)
        result = job_call((JobRequest){.operation = JOB_FORK, .target = child, .argument = pid,
                                       .exit_identity = record.identity,
                                       .fork_options = flags & KERNEL_CLONE_PARENT ? JOB_FORK_INHERIT_PARENT : 0},
                          -1, NULL);
    if (!result) {
        char byte = 0;
        ssize_t written;
        do { written = send(ready[1], &byte, sizeof(byte), MSG_NOSIGNAL); } while (written < 0 && errno == EINTR);
        if (written != sizeof(byte)) result = -darwin_linux_errno(errno);
    }
    close(ready[1]);
    if (child > 0 && result < 0) {
        // The child ends without running: closing `ready` ends its wait (_exit(125)).
        for (DarwinHostChild **entry = &task.host_children; *entry; entry = &(*entry)->next)
            if ((*entry)->host == child) {
                forget_host_child(entry);
                break;
            }
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        if (objects) kernel_objects_fork(task.memory, pid, 1);
        if (files) kernel_files_fork_prepare(&task.kernel_files, pid, 1);
    }
    return result < 0 ? result : child;
}

static void release_inline_copy(void *saved, KernelVforkChild *child) {
    (void)saved;
    guest_fd_table_after_fork(&child->files);
    if (kernel_vfork_release(child)) free(child);
}

static void become_inline_exec_worker(KernelTask *caller, int32_t guest) {
    shared_instance.processes.self = guest;
    shared_instance.processes.lock_host = getpid();
    kernel_local_instance_forked(&shared_instance);
    kernel_epoll_forked(host_events_registry());
    guest_fd_table_after_fork(&task.files);

    for (DarwinGuestThread *thread = threads; thread; thread = thread->next) {
        if (&thread->task == caller) continue;
        KernelVforkChild *other = kernel_vfork_child(thread->task.process);
        if (other) {
            kernel_seccomp_clear(&thread->task);
            guest_fd_table_after_fork(&other->files);
            if (kernel_vfork_abandon(other)) free(other);
        }
    }
    KernelVforkChild *child = kernel_vfork_child(caller->process);
    kernel_vfork_unshare_files(child);
    guest_fd_table_restore(&task.files, &child->files);
    kernel_files_move(&task.kernel_files, &child->kernel_files);
    kernel_seccomp_after_fork(&process, caller);
    kernel_vfork_become(caller, &process, release_inline_copy);
    caller->syscall_host = &darwin_guest_host;

    kernel_files_after_fork(&task.kernel_files, 1);
    darwin_futex_reset_after_fork();
    signals_after_fork(guest, 1, 0);
    kernel_sysvipc_after_fork();
    task.engine->forked();
}

// The guest has resolved execve in its old image. A native child waits behind
// a gate while the parent binds the existing guest PID to its host PID.
static int64_t fork_inline_exec(KernelTask *caller, KernelFiles *files, int *installed) {
    int32_t guest = caller->process->pid;
    int error = prepare_fork_poll_descriptions(files->table);
    if (error) return error;
    int ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ready)) return -darwin_linux_errno(errno);
    error = kernel_files_fork_prepare(files, guest, 0);
    int files_prepared = !error;
    if (!error) error = kernel_objects_fork(task.memory, guest, 0);
    int memory_prepared = !error;
    KernelProcessTable *table = &shared_instance.processes;
    KernelPidRecord record;
    if (!error) error = kernel_ptable_get(table, guest, &record);
    pid_t host = -1;
    char byte;
    if (!error) {
        sigset_t previous;
        host = fork_host_child(&previous);
        if (!host) {
            close(ready[0]);
            ssize_t received;
            do received = read(ready[1], &byte, sizeof(byte)); while (received < 0 && errno == EINTR);
            if (received != sizeof(byte)) _exit(125);
            become_inline_exec_worker(caller, guest);
            pthread_sigmask(SIG_SETMASK, &previous, NULL);
            *installed = ready[1];
            return 0;
        }
        error = host < 0 ? -darwin_linux_errno(errno) : 0;
    }
    close(ready[1]);
    if (!error) error = watch_host_child(host, guest, record.identity);
    if (!error)
        error = (int)job_call((JobRequest){.operation = JOB_FORK, .target = host, .argument = guest,
                                           .exit_identity = record.identity}, -1, NULL);
    if (error) {
        close(ready[0]);
        if (host > 0) {
            for (DarwinHostChild **entry = &task.host_children; *entry; entry = &(*entry)->next)
                if ((*entry)->host == host) {
                    forget_host_child(entry);
                    break;
                }
            while (waitpid(host, NULL, 0) < 0 && errno == EINTR) {}
        }
        if (memory_prepared) kernel_objects_fork(task.memory, guest, 1);
        if (files_prepared) kernel_files_fork_prepare(files, guest, 1);
        return error;
    }
    kernel_ptable_set_host(table, guest, host, 0);
    kernel_files_after_fork(files, 0);
    byte = 1;
    // Once registered, the native child owns the completion. If it dies
    // before installing the image, its wait status is still for this PID.
    ssize_t sent;
    do sent = send(ready[0], &byte, sizeof(byte), MSG_NOSIGNAL); while (sent < 0 && errno == EINTR);
    if (sent == sizeof(byte)) {
        unlock_sockets();
        while (read(ready[0], &byte, sizeof(byte)) < 0 && errno == EINTR) {}
        lock_sockets();
    }
    close(ready[0]);
    return host;
}

void darwin_guest_on_exit(int status) {
    kernel_builtin_exit(&vfs);
    kernel_tmpfs_rights_exit(process.instance);
    // A forked process's end is the supervisor's to attest, and its parent's worker imports it
    // (darwin_instance_shared_import): it leaves its CPU times. The first process, which the
    // supervisor started, reports its own.
    KernelPidRecord self;
    if (!kernel_ptable_get(&shared_instance.processes, process.pid, &self) && self.parent) {
        struct rusage own;
        if (!getrusage(RUSAGE_SELF, &own))
            kernel_ptable_exit_usage(&shared_instance.processes, process.pid, usage_ns(own.ru_utime),
                                     usage_ns(own.ru_stime));
        return;
    }
    darwin_instance_shared_exited(&shared_instance, getpid(), (status & 255) << 8);
}

// The backing file of the System V objects, shared by the instance's processes: made with its
// owner's mode, not the guest's umask, below the guest's /tmp.
static int sysv_open_backing(size_t total_size) {
    KernelPath path;
    int error = kernel_path_resolve(&task.kernel_files, KERNEL_AT_FDCWD, "/tmp/.vmia-sysvipc", KERNEL_PATH_FOLLOW,
                                    &path);
    if (error) return error;
    KernelOpened opened = {0};
    const KernelMount *mount = path.mount;
    error = mount->ops->open ? mount->ops->open(mount->fs, path.node, path.rest, KOPEN_RDWR | KOPEN_CREAT, 0600, &opened)
                             : -LINUX_EROFS;
    if (!error) kernel_path_changed(&path);
    kernel_path_release(&path);
    if (error) return error;
    int host = darwin_file_mappable(kernel_opened_resource(&opened));
    int fd = host < 0 ? -1 : fcntl(host, F_DUPFD_CLOEXEC, 0);
    error = host < 0 ? -LINUX_EIO : fd < 0 ? -darwin_linux_errno(errno) : 0;
    kernel_opened_release(&opened);
    if (error) return error;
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
    exec_host_block(task.memory);
    pthread_mutex_unlock(task.lock);
}

static void sysv_lock(void) {
    pthread_mutex_lock(task.lock);
    exec_host_unblock(task.memory);
}

static int sysv_map_add(uint64_t addr, uint64_t size, unsigned perms) {
    if (task.memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -LINUX_ENOMEM;
    GuestRegion *regions = realloc(task.memory->regions, (task.memory->region_count + 1) * sizeof(*regions));
    if (!regions) return -LINUX_ENOMEM;
    task.memory->regions = regions;
    regions[task.memory->region_count++] = (GuestRegion){.start = {addr}, .size = size, .permissions = perms};
    return 0;
}

static int sysv_map_remove(uint64_t addr, uint64_t size) {
    exec_invalidate(task.memory, addr, size);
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

static int64_t map_sysv_checkpoint(size_t size, unsigned perms, int fd, uint64_t offset) {
    struct stat status;
    if (fstat(fd, &status)) return -darwin_linux_errno(errno);
    KernelObjectKey key = {.kind = KERNEL_OBJECT_HOST_FILE, .key = {status.st_dev, status.st_ino}};
    KernelObjectId object = {0};
    int error = task.memory->objects ? kernel_object_get(task.memory->objects, &key, &object) : 0;
    if (error) return error;
    int protection = PROT_READ | ((perms & GUEST_WRITE) ? PROT_WRITE : 0);
    void *mapped = darwin_guest_map(NULL, size, protection, MAP_SHARED, fd, (off_t)offset);
    if (mapped == MAP_FAILED) {
        error = -darwin_linux_errno(errno);
    } else {
        error = mm_record_map_object(task.memory, (uintptr_t)mapped, size, perms, object, offset);
        if (error) darwin_guest_unmap(mapped, size);
    }
    if (error) {
        kernel_objects_unlisted(task.memory, object);
        return error;
    }
    return (int64_t)(uintptr_t)mapped;
}

static int unmap_sysv_checkpoint(uint64_t address, uint64_t size) {
    MmSpace space = darwin_checkpoint_memory_space(task.memory);
    return mm_unmap(&space, address, size);
}

static KernelSysvIpcHost sysv_host(void) {
    bool checkpoint = darwin_checkpoint_memory_active();
    return (KernelSysvIpcHost){
        .memory = task.memory,
        .open_backing = sysv_open_backing,
        .unlock = sysv_unlock,
        .lock = sysv_lock,
        .map_add = sysv_map_add,
        .map_remove = sysv_map_remove,
        .map_shared = checkpoint ? map_sysv_checkpoint : NULL,
        .unmap_shared = checkpoint ? unmap_sysv_checkpoint : NULL,
    };
}

static int restore_sysv_checkpoint(SnapshotReader *in, const MmSpace *space) {
    KernelSysvIpcHost host = sysv_host();
    return kernel_sysvipc_snapshot_restore(&host, in, space->low, space->high);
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
    int err = darwin_sample_clock((uint32_t)clk, 0, now);
    if (err) return err;
    int64_t ds = req[0] - now[0];
    int64_t dn = req[1] - now[1];
    if (dn < 0) { --ds; dn += 1000000000; }
    if (ds < 0 || (ds == 0 && dn <= 0)) return 0;
    struct timespec delay = {(time_t)ds, (long)dn}, left = {0, 0};
    int status, syserr;
    for (;;) {
        exec_host_block(task.memory);
        pthread_mutex_unlock(task.lock);
        status = nanosleep(&delay, &left);
        syserr = errno;
        pthread_mutex_lock(task.lock);
        exec_host_unblock(task.memory);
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
    if (dwho == RUSAGE_CHILDREN) {
        // The children the process waited for, as the table counts them.
        KernelPidRecord self;
        if (!kernel_ptable_get(&shared_instance.processes, process.pid, &self)) {
            ru.ru_utime = usage_time(self.children_user_ns);
            ru.ru_stime = usage_time(self.children_system_ns);
        }
    }
    return copy_guest_rusage(addr, &ru);
}

// futex, its waiters known by tid, so that a signal for one interrupts its wait (darwin_guest_kick).
static int64_t futex_guest(KernelTask *caller, const uint64_t args[6]) {
    DarwinGuestThread *thread = darwin_guest_thread_current();
    uint32_t command = (uint32_t)args[1] & ~(uint32_t)(KERNEL_FUTEX_PRIVATE_FLAG | KERNEL_FUTEX_CLOCK_REALTIME);
    if ((command == KERNEL_FUTEX_WAIT || command == KERNEL_FUTEX_WAIT_BITSET) && kernel_signal_deliverable(caller))
        return -LINUX_EINTR;
    return darwin_futex_tid(task.memory, task.lock, args, thread ? (uint32_t)thread->tid : 0);
}

static int import_unix_file(int fd, mode_t mode, GuestFdResource *resource) {
    if (S_ISCHR(mode)) return darwin_character_file(fd, resource);
    if (S_ISREG(mode)) return darwin_native_file(fd, resource);
    if (S_ISFIFO(mode)) return darwin_stream_file(fd, resource);
    close(fd);
    return -LINUX_EOPNOTSUPP;
}

static int64_t operation(KernelTask *kernel_task, GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SENDMSG || op == GUEST_RECVMSG) {
        const GuestFdResource *resource = guest_fd_get(&task.files, (int)(uint32_t)args[0]);
        if (resource && guest_socket_is_local(*resource)) return darwin_unix_message(&sockets, op, args, import_unix_file);
    }
    if (op >= GUEST_SOCKET && op <= GUEST_SENDMMSG) return guest_socket_operation(&sockets, op, args);
    switch (op) {
    case GUEST_TIMERFD_CREATE:
        return kernel_timerfd_create(&task.files, (int)(uint32_t)args[0], (unsigned)args[1]);
    case GUEST_TIMERFD_SET:
        return kernel_timerfd_settime_guest(&task.files, task.memory, args);
    case GUEST_TIMERFD_GET:
        return kernel_timerfd_gettime_guest(&task.files, task.memory, args);
    case GUEST_GETRANDOM: return darwin_guest_random(task.memory, args);
    case GUEST_CLOCK_GETTIME: case GUEST_CLOCK_GETRES: case GUEST_GETTIMEOFDAY:
        return linux_clock_operation(task.memory, op, args, darwin_sample_clock);
    case GUEST_NANOSLEEP: return guest_nanosleep(args[0], args[1]);
    case GUEST_CLOCK_NANOSLEEP: return guest_clock_nanosleep(args[0], args[1], args[2], args[3]);
    case GUEST_MSYNC: return guest_msync(args[0], args[1], args[2]);
    case GUEST_GETRUSAGE: return guest_getrusage((int32_t)args[0], args[1]);
    case GUEST_FUTEX: return futex_guest(kernel_task, args);
    case GUEST_YIELD:
        exec_host_block(task.memory);
        pthread_mutex_unlock(task.lock);
        sched_yield();
        pthread_mutex_lock(task.lock);
        exec_host_unblock(task.memory);
        return 0;
    case GUEST_PIPE: return pipe_guest(kernel_task->syscall_host->files, args[0], args[1]);
    case GUEST_MMAP:
        return darwin_checkpoint_memory_active() ? map_checkpoint_guest(args)
                                                 : map_guest(kernel_task->syscall_host->files, args);
    case GUEST_MADVISE: return guest_madvise(args[0], args[1], args[2]);
    case GUEST_MINCORE: return guest_mincore(args[0], args[1], args[2]);
    case GUEST_MPROTECT: case GUEST_MUNMAP: case GUEST_MREMAP: {
        if (darwin_checkpoint_memory_active()) {
            MmSpace space = darwin_checkpoint_memory_space(task.memory);
            if (op == GUEST_MPROTECT) return mm_protect(&space, args[0], args[1], args[2]);
            if (op == GUEST_MUNMAP) return mm_unmap(&space, args[0], args[1]);
            return mm_remap(&space, args);
        }
        if (op == GUEST_MPROTECT) return change_guest_memory(args[0], args[1], args[2], MEMORY_PROTECT, NULL);
        if (op == GUEST_MUNMAP) return change_guest_memory(args[0], args[1], 0, MEMORY_UNMAP, NULL);
        return mremap_guest(args);
    }
    case GUEST_MEMFD_CREATE: return memfd_create_guest(args[0], args[1]);
    case GUEST_BRK: return (int64_t)task.brk;
    case GUEST_FORK: {
        if (darwin_checkpoint_memory_active()) return -LINUX_ENOTSUP;
        // A copy of the process: core runs a vfork as one here (GuestHost.clone_fs_vfork).
        const uint64_t fork_flags = KERNEL_CLONE_PARENT_SETTID | KERNEL_CLONE_CHILD_SETTID |
                                    KERNEL_CLONE_CHILD_CLEARTID | KERNEL_CLONE_NEWUSER | KERNEL_CLONE_NEWPID |
                                    KERNEL_CSIGNAL | KERNEL_CLONE_PARENT | KERNEL_CLONE_CLEAR_SIGHAND;
        if (args[0] & ~fork_flags) return -LINUX_EINVAL;
        if (args[1] && ((args[1] & 15) || args[1] < 16 ||
            guest_memory_prefix(task.memory, (GuestAddress){args[1] - 16}, 16, GUEST_WRITE) != 16))
            return -LINUX_EFAULT;
        return fork_guest(kernel_task, args);
    }
    case GUEST_EXECVE: return exec_guest(kernel_task, args);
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
        if (pid && pid != process.pid) return -LINUX_EPERM;
        if (res >= 16) return -LINUX_EINVAL;
        if (args[3]) {
            if (copy_guest_value(args[3], task.rlimits[res], sizeof(task.rlimits[res]), 1))
                return -LINUX_EFAULT;
        }
        if (args[2]) {
            uint64_t lim[2];
            if (copy_guest_value(args[2], lim, sizeof(lim), 0)) return -LINUX_EFAULT;
            if (lim[0] > lim[1]) return -LINUX_EINVAL;
            if (lim[1] > task.rlimits[res][1] && !kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_RESOURCE))
                return -LINUX_EPERM;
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
        KernelSysvIpcHost shost = sysv_host();
        return kernel_sysvipc_op(&shost, args[0], args + 1);
    }
    default: return -38;
    }
}

int64_t darwin_inline_child_operation(KernelTask *caller, GuestOperation op, const uint64_t args[6]) {
    // These operations use the shared address space and the caller's FD table.
    // Process-level adapters require a way to address the inline child's identity.
    switch (op) {
    case GUEST_PIPE: case GUEST_EXECVE:
    case GUEST_NANOSLEEP: case GUEST_CLOCK_NANOSLEEP:
    case GUEST_BRK: case GUEST_MMAP: case GUEST_MPROTECT: case GUEST_MUNMAP: case GUEST_MREMAP:
    case GUEST_MADVISE: case GUEST_MINCORE: case GUEST_MSYNC:
        return operation(caller, op, args);
    default: return -LINUX_ENOSYS;
    }
}

GuestHost darwin_guest_host = {
    .files = &task.files, .kernel_files = &task.kernel_files, .operation = operation, .events = &host_events,
};

const GuestSockets *darwin_guest_sockets(void) { return &sockets; }
