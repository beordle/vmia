#include "core/net/egress.h"
#include "core/net/loopback.h"
#include "core/sched/sched.h"
#include "host/posix/kernel_thread.h"
// The macOS worker's guest process (darwin_guest.h): its signals, threads, memory and processes.
//
// Its files are on the mount table (core/fd/files.h), and core/ answers their system calls
// (core/fd/sys_file.h): the launcher's host directories are proxy file systems (proxy_fs.h), the
// kernel's /proc, /dev and /sys are mounted over them, and the host's files are guest open files
// (darwin_file.h).

#include "darwin_guest.h"
#include "display/display_cocoa.h"
#include "gui_qos.h"
#include "core/task/darwin_cfprefsd.h"
#include "core/task/darwin_syscall.h"
#include "window_memory.h"
#include "darwin_file.h"
#include "fixed_native.h"
#include "ulock.h"
#include "../posix/usage.h"
#include "guest_futex.h"
#include "guest_services.h"
#include "host_abilities.h"
#include "instance_jobs.h"
#include "instance_record.h"
#include "instance_shared.h"
#include "proxy_fs.h"
#include "shared_cache.h"
#include "../posix/host_events.h"
#include "../../abi/guest_abi.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_net_offline.h"
#include "host/posix/snapshot_session.h"
#include "core/tty/pty.h"
#include "host/posix/pty_bridge.h"
#include "core/task/sys_cred.h"
#include "core/task/sys_process.h"
#include "core/task/exec_hooks.h"
#include "core/fd/file_lock.h"
#include "core/event/futex.h"
#include "../../core/host_sync.h"
#include "core/mm/mm.h"
#include "core/task/signalfd.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/seccomp.h"
#include "core/task/vfork.h"
#include "core/task/execve.h"
#include "core/task/inprocess.h"
#include "core/net/socket.h"
#include "../../core/fs/imagefs.h"
#include "../../core/fs/mount_plan.h"
#include "../../core/fs/mount_space.h"
#include "../../core/fs/builtin.h"
#include "../../core/fs/imagefs.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <signal.h>
#include <stdatomic.h>
#include <mach/mach.h>
#include "darwin_vm.h"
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

// One guest process this host process runs (darwin_guest.h): its kernel process and what is its own
// beside it. The first, `root`, is the one the worker was started for; with guest processes in the
// host process (darwin_guest_set_inprocess), its forks and vfork children's execve make the others
// (darwin_guest_process_new). A task's process is one of them, or a vfork child's that runs on one of
// their threads (owner_of).
typedef struct DarwinGuestProcess {
    KernelProcess process; // first
    GuestMemory *memory;
    DarwinGuestSpace *space; // where `memory` is, when window_memory.h keeps it (NULL: the host's own)
    GuestFdTable files;
    KernelFiles kernel_files;
    KernelFutexTable futexes;
    struct DarwinCacheSeed *cache_seed; // immutable, inherited by host fork across guest exec
    GuestSockets sockets;  // over its memory and files (KernelProcess.files, .sockets)
    uint64_t brk;
    uint64_t image_base;
    size_t image_size;
    uint64_t rlimits[16][2];
    // Its live threads. Changes take threads_lock, with the process's SIGNAL locks held (a thread
    // starts under its creator's clone, ALL, and ends under SIGNAL), so that either is enough to
    // read them: SIGNAL for system calls, threads_lock for the relays, which take no lock of the
    // process to read them.
    struct DarwinGuestThread *threads;
    // The thread that relays its signals (relay_signals), until `relay_stop`.
    pthread_t relay;
    int relay_started;
    int exit_ran;
    _Atomic int relay_stop;
    struct DarwinGuestProcess *next; // the host process's processes, under threads_lock
} DarwinGuestProcess;

static DarwinGuestProcess root;
// DarwinGuestProcess.rlimits of every process, a leaf.
static pthread_mutex_t limits_lock = PTHREAD_MUTEX_INITIALIZER;
// The host process's guest processes, root first (under threads_lock).
static DarwinGuestProcess *processes = &root;
// Guest processes in this host process (darwin_guest_set_inprocess), or NULL.
static KernelInprocess *inprocess;

// The guest process whose memory, descriptors and file state `process` uses: its own, or the one a
// vfork child runs on a thread of (core/task/vfork.h).
static DarwinGuestProcess *owner_of(const KernelProcess *process) {
    for (KernelProcess *parent; process && (parent = kernel_vfork_parent(process)); process = parent) {}
    return process ? (DarwinGuestProcess *)(void *)process : &root;
}

// The guest process of the system call this host thread runs (kernel_current), or the root's: what
// setting up the root and its first program use.
static DarwinGuestProcess *current(void) { return kernel_current ? owner_of(kernel_current->process) : &root; }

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

// What the macOS worker keeps for the host process, whichever guest processes it runs: the mount
// table's host directories, the instance's channel, the engine, its host children (under
// children_lock). Each guest process has core's locks of its own; the engine's
// lock is the engine's, which no system call holds while core runs it.
static struct {
    ProxyFs mounts[ROOTFS_MOUNT_MAX];
    DarwinBootCode boot_code;
    KernelMount devices; // the lower layer of the kernel's /dev (darwin_devices_ops)
    int broker;
    int lifetime; // only standalone workers, inherited across native fork
    pid_t supervisor;
    _Atomic(KernelRecording *) history;
    int trace_fd;
    const DarwinGuestEngine *engine;
    DarwinHostChild *host_children;
    _Atomic int host_child_count;
    _Atomic uint64_t host_exits_seen;
    _Atomic uint64_t host_exits_imported;
    _Atomic int64_t child_rescan_ns; // relay only, on the host's clock; cleared on a native child event
    int child_events; // the kqueue that watches them and restored children, -1 until it watches one
    uint8_t *dock_icon_buf;
    size_t dock_icon_len;
    _Atomic int dock_icon_applied;
} task = {.trace_fd = -1, .child_events = -1};
static KernelMountTable mounts; // the guest's mount table, core's (core/fs/mount_plan.h)
static KernelLocalInstance shared_instance;

static KernelEgressConfig darwin_egress;

// What the worker gives (darwin_guest_set_settings), or NULL: its own streams, a direct network.
static DarwinGuestSettings *given;

InstanceJobs *darwin_guest_local_jobs(void) { return given ? given->local_jobs : NULL; }

const DarwinHost *darwin_guest_mach_host(void) { return given ? given->mach : NULL; }

void darwin_guest_set_settings(DarwinGuestSettings *settings) {
    given = settings;
    if (darwin_guest_host_display()) darwin_gui_application_role();
}

int darwin_guest_host_display(void) { return given && given->gui_host; }

int32_t darwin_guest_display_session(void) {
    audit_token_t token;
    mach_msg_type_number_t count = TASK_AUDIT_TOKEN_COUNT;
    if (task_info(mach_task_self(), TASK_AUDIT_TOKEN, (task_info_t)&token, &count) != KERN_SUCCESS ||
        count != TASK_AUDIT_TOKEN_COUNT) return 0;
    return (int32_t)token.val[6];
}

static int configure_egress(Instance *instance) {
    unsigned line = 0;
    const char *error = kernel_egress_setup(&darwin_egress, given ? given->egress : NULL, given ? given->dns : NULL,
                                            instance->dns_map, instance->dns_cache, instance->dial != NULL, NULL,
                                            &line);
    if (error) {
        if (line) fprintf(stderr, "vmia: --dns rule %u: %s\n", line, error);
        else fprintf(stderr, "vmia: --egress: %s\n", error);
        kernel_egress_release(&darwin_egress);
        return -1;
    }
    instance->egress = kernel_egress_of(&darwin_egress);
    // With nowhere to go, the guest's sockets are no host sockets (host_net_offline.h): the App
    // Sandbox of --egress deny has no network (refactor/45-sandbox.md).
    if (posix_host_net_set_offline(!kernel_egress_reaches_outside(&darwin_egress))) {
        fprintf(stderr, "vmia: --egress: out of memory\n");
        kernel_egress_release(&darwin_egress);
        return -1;
    }
    return 0;
}

// The ports the host may reach the guest's sockets at (-p), as docker -p takes them, in the
// instance's loopback table (core/net/loopback.h), which its every process shares: the first
// process enters them, a restore too, as a snapshot keeps none.
static int publish_ports(Instance *instance) {
    for (size_t i = 0; given && i < given->publish_count; ++i) {
        KernelLoopbackName name;
        if (kernel_loopback_parse_publish(given->publish[i], &name) ||
            instance->loopback(instance, KERNEL_LOOPBACK_PUBLISH, &name, &name)) {
            fprintf(stderr, "vmia: -p %s: must be [ADDRESS:]HOST_PORT:GUEST_PORT[/tcp|/udp], with each guest port once\n",
                    given->publish[i]);
            return -1;
        }
    }
    return 0;
}

static int64_t unix_host_handle(const GuestFdResource *resource) {
    switch (resource->kind) {
    case GUEST_FILE_SOCKET: {
        // A socket of an instance with no network is no descriptor: it stays in its process.
        int64_t handle = guest_socket_export_native(*resource);
        return handle >= 0 && posix_host_net_is_offline((KernelHostSocket)handle) ? -1 : handle;
    }
    case GUEST_FILE_NATIVE: case GUEST_FILE_DIRECTORY: case GUEST_FILE_STREAM: case GUEST_FILE_PTY_SLAVE:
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
    if (S_ISSOCK(info.st_mode)) {
        GuestSockets sockets = current()->sockets;
        KernelFiles *files = kernel_task_files(kernel_current);
        sockets.files = files->table;
        sockets.kernel_files = files;
        return guest_socket_wrap_native(&sockets, (uintptr_t)fd, (unsigned)flags, out);
    }
    if (S_ISREG(info.st_mode)) return darwin_native_file(fd, out);
    if (S_ISDIR(info.st_mode)) return darwin_proxy_file(fd, NULL, 0, out);
    if (S_ISFIFO(info.st_mode)) return darwin_stream_file(fd, out);
    if (S_ISCHR(info.st_mode)) return darwin_character_file(fd, out);
    close(fd);
    return -LINUX_EOPNOTSUPP;
}

// The pid /proc/self shows, the calling process's, as Linux's (its parent's, of the instance's table).
static int64_t darwin_vfs_pid(void) { return kernel_current ? kernel_current->process->pid : root.process.pid; }
static int64_t darwin_vfs_ppid(void) {
    int32_t parent = kernel_ptable_parent(kernel_process_table(&root.process), (int32_t)darwin_vfs_pid());
    return parent > 0 ? parent : 0;
}

void darwin_guest_unlock_for_wait(void) { kernel_block_begin_current(); }
void darwin_guest_lock_after_wait(void) { kernel_block_end_current(); }

// What a sleep in the host lets go of: the locks of the calling task's system call
// (kernel_block_begin), which are core's.
static const KernelBlockHooks *const darwin_io_hooks = &kernel_block_hooks;

int darwin_linux_errno(int error) {
    return linux_errno_from_posix(error);
}

KernelProcess *darwin_guest_process(void) { return &root.process; }

void darwin_guest_show_cpu(const GuestCpuModel *model) { mounts.vfs.proc.cpu = model; }
const GuestCpuModel *darwin_guest_cpu(void) { return mounts.vfs.proc.cpu; }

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

enum { FAULT_SIGNALS = 1u << (SIGSEGV - 1) | 1u << (SIGBUS - 1) | 1u << (SIGILL - 1) | 1u << (SIGTRAP - 1) };

static _Atomic(const DarwinSignalEngine *) signal_engine;
// What changes the processes' lists of threads (DarwinGuestProcess.threads) and the list of
// processes takes. After core's locks and children_lock, before the engine's.
static pthread_mutex_t threads_lock = PTHREAD_MUTEX_INITIALIZER;
// Passes of darwin_guest_service_children over the processes, under threads_lock: a process that
// left the list is freed once none is left (darwin_guest_process_free).
static unsigned relaying;
static _Thread_local DarwinGuestThread *current_thread;

int32_t darwin_guest_thread_id(const KernelTask *thread) {
    KernelProcessTable *table = kernel_process_table(thread->process);
    int32_t tid = kernel_ptable_add_thread(table, thread->process->pid, 0);
    if (tid < 0) return tid;
    int error = kernel_ptable_set_cred(table, tid, kernel_task_cred(thread));
    if (error) kernel_ptable_remove_thread(table, tid);
    return error ? error : tid;
}

void darwin_guest_thread_attach(DarwinGuestThread *thread, pthread_t host) {
    thread->host = host;
    atomic_store_explicit(&thread->kicked, 0, memory_order_relaxed);
    DarwinGuestProcess *self = owner_of(thread->task.process);
    pthread_mutex_lock(&threads_lock);
    thread->next = self->threads;
    self->threads = thread;
    kernel_task_set_tid(&thread->task, thread->tid);
    kernel_task_link(&thread->task);
    pthread_mutex_unlock(&threads_lock);
}

void darwin_guest_thread_detach(DarwinGuestThread *thread) {
    DarwinGuestProcess *self = owner_of(thread->task.process);
    pthread_mutex_lock(&threads_lock);
    for (DarwinGuestThread **link = &self->threads; *link; link = &(*link)->next)
        if (*link == thread) {
            *link = thread->next;
            break;
        }
    pthread_mutex_unlock(&threads_lock);
    kernel_task_unlink(&thread->task);
    kernel_task_release(&thread->task);
    kernel_ptable_remove_thread(kernel_process_table(&self->process), thread->tid);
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
    for (DarwinGuestThread *thread = current()->threads; thread; thread = thread->next)
        if (thread->tid == tid) return thread;
    return NULL;
}

void darwin_guest_kick(DarwinGuestThread *thread) {
    const DarwinSignalEngine *engine = atomic_load_explicit(&signal_engine, memory_order_acquire);
    if (engine && engine->kick) {
        engine->kick(thread);
        return;
    }
    darwin_futex_interrupt_tid(&owner_of(thread->task.process)->futexes, (uint32_t)thread->tid);
    if (!atomic_exchange_explicit(&thread->kicked, 1, memory_order_acq_rel)) pthread_kill(thread->host, SIGURG);
}

static uint32_t engine_signals(void) {
    const DarwinSignalEngine *engine = atomic_load_explicit(&signal_engine, memory_order_acquire);
    return FAULT_SIGNALS | (engine ? engine->host_signals : 0);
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
        int32_t guest = kernel_ptable_pid_of_host(kernel_process_table(&root.process), info->si_pid);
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
// stop guest code for them. A SIGURG the worker sent is only a kick. Several guest processes in
// the host process (darwin_guest_set_inprocess): what this very host process sent itself is the
// interrupted thread's process's; anything else came from outside the instance for the host
// process, and is the root's (as on Linux, host/linux/signals.c), whichever thread the host gave
// it to.
static void catch_signal(int host, siginfo_t *info, void *context) {
    // A host child's own SIGCHLD: the table sends the guest parent the child's (darwin_guest.c,
    // "Host children").
    if (host == SIGCHLD && info->si_code > 0 && info->si_code < SI_USER) return;
    int saved_errno = errno;
    DarwinGuestThread *thread = current_thread;
    if (host != SIGURG || !thread || !atomic_exchange_explicit(&thread->kicked, 0, memory_order_acq_rel)) {
        LinuxSignalfdSiginfo record = guest_siginfo(host, info);
        DarwinGuestProcess *self = thread ? owner_of(thread->task.process) : &root;
        if (inprocess && self != &root && info->si_pid != getpid())
            kernel_signal_post(&root.process, NULL, HOST_SIGNAL_PROCESS, &record);
        else
            kernel_signal_post(&self->process, thread ? &thread->task : NULL, HOST_SIGNAL_PROCESS, &record);
    }
    const DarwinSignalEngine *engine = atomic_load_explicit(&signal_engine, memory_order_acquire);
    if (thread && engine && engine->interrupt) engine->interrupt(context);
    errno = saved_errno;
}

static int wait_signal(KernelProcess *waiting, uint32_t seen, int64_t *timeout_ns) {
    if (timeout_ns && *timeout_ns <= 0) return -LINUX_ETIMEDOUT;
    int64_t start = kernel_clock_monotonic_ns();
    (void)waiting;
    kernel_block_begin_current();
    int result = __ulock_wait2(UL_COMPARE_AND_WAIT, &waiting->signal_events, seen,
                               timeout_ns ? (uint64_t)*timeout_ns : 0, 0);
    int error = errno;
    kernel_block_end_current();
    if (timeout_ns) *timeout_ns -= kernel_clock_monotonic_ns() - start;
    return result < 0 && error == ETIMEDOUT ? -LINUX_ETIMEDOUT : 0;
}

static void signal_posted(KernelProcess *posted) {
    __ulock_wake(UL_COMPARE_AND_WAIT | ULF_WAKE_ALL, &posted->signal_events, 0);
}

// The thread of `self` a child's signal `signo` falls back to (kernel_signal_post_child): one that
// blocks it, else the running one when it is one of `self`'s. Under threads_lock.
static KernelTask *child_signal_recipient(DarwinGuestProcess *self, uint32_t signo) {
    uint64_t bit = UINT64_C(1) << (signo - 1);
    for (DarwinGuestThread *thread = self->threads; thread; thread = thread->next)
        if (kernel_vfork_thread_mask(&thread->task, &self->process) & bit) return &thread->task;
    return current_thread && owner_of(current_thread->task.process) == self ? &current_thread->task : NULL;
}

static void route_signal(int signal, HostSignalRoute route) {
    int host = darwin_linux_to_darwin_sig(signal);
    if (!host || (engine_signals() & 1u << (host - 1))) return;
    // No SA_RESTART: a host call the signal interrupts fails with EINTR, and the kernel decides
    // whether the guest's call does too. The worker's kicks come as SIGURG: it stays caught.
    struct sigaction action = {.sa_sigaction = catch_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigfillset(&action.sa_mask);
    // Nor SIGCHLD: ignored, XNU would reap the host children itself (collect_host_children). Nor
    // where the host process runs several guest processes: one's disposition is not another's.
    if (route == HOST_SIGNAL_IGNORE && host != SIGURG && host != SIGCHLD && !inprocess)
        action = (struct sigaction){.sa_handler = SIG_IGN};
    sigaction(host, &action, NULL);
}

// Darwin's default action of the signal, raised on this thread; Darwin has no real-time signals,
// whose default action ends the process. Returns once the process is continued, when the action
// was to stop it. Async-signal-safe.
#if defined(__aarch64__)
extern void darwin_host_crash_report(int linux_sig) __attribute__((weak));
#endif

static void darwin_guest_on_exit_locked(int status, int signal_lock_held);

static void record_worker_end(unsigned cause, int signal, int result) {
    KernelRecording *log = atomic_load_explicit(&task.history, memory_order_acquire);
    if (log) instance_record(log, REC_WORKER_END, cause, task.supervisor, getpid(), signal, 0, result);
}

static void default_action(int signal) {
#if defined(__aarch64__)
    if (darwin_host_crash_report) darwin_host_crash_report(signal);
#endif
    int host = darwin_linux_to_darwin_sig(signal);
    if (!darwin_host_abilities()->owns_process) {
        // The host process is not the instance's (an app's): the instance ends with the signal, and
        // a stop stops nothing, as nothing outside the instance waits for it.
        if (signal >= 19 && signal <= 22) return; // SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU
        darwin_host_end(128 + signal);
    }
    if (signal < 19 || signal > 22) record_worker_end(REC_HOST_GUEST_SIGNAL, host, 128 + signal);
    if (!host) {
        darwin_guest_on_exit_locked(128 + signal, 1);
        _exit(128 + signal);
    }
    if (signal < 19 || signal > 22)
        darwin_guest_on_exit_locked(128 + signal, 1);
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

// A relay can deliver a fatal signal while holding the signal lock. In an app,
// pthread_exit on the relay would strand that lock. Let the guest threads
// unwind instead, including the root when the app stops the instance.
static int end_alone(KernelProcess *process, int signal) {
    if (process == &root.process && !darwin_host_abilities()->owns_process) {
        kernel_process_end_request(process, signal);
        return 1;
    }
    return inprocess ? kernel_inprocess_end_signal(inprocess, &owner_of(process)->process, signal) : 0;
}

// HostThread.cpu_time: the Mach thread's basic info, which any thread of the task can ask for.
static int cpu_time(KernelTask *task, uint64_t *user_ns, uint64_t *system_ns) {
    const DarwinGuestThread *thread = (const DarwinGuestThread *)task;
    *user_ns = *system_ns = 0;
    pthread_t owner = task->cpu_sliced ? (pthread_t)task->cpu_worker : thread->host;
    if (!owner) return 0; // not attached or not dispatched
    thread_basic_info_data_t info;
    mach_msg_type_number_t count = THREAD_BASIC_INFO_COUNT;
    if (thread_info(pthread_mach_thread_np(owner), THREAD_BASIC_INFO, (thread_info_t)&info, &count) !=
        KERN_SUCCESS)
        return -LINUX_ESRCH;
    *user_ns = (uint64_t)info.user_time.seconds * 1000000000 + (uint64_t)info.user_time.microseconds * 1000;
    *system_ns = (uint64_t)info.system_time.seconds * 1000000000 + (uint64_t)info.system_time.microseconds * 1000;
    return 0;
}

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = interrupt_task, .start = posix_kernel_thread_start,
                                       .cpu_time = cpu_time};
static const HostProc host_proc = {.route_signal = route_signal, .default_action = default_action,
                                   .end_alone = end_alone};
// The worker's Host: these, with the engine's memory and task tables (DarwinGuestEngine.mem, .task)
// or this file's (darwin_guest_mem, darwin_guest_task); set by darwin_guest_init.
static Host host_system = {.thread = &host_thread, .proc = &host_proc, .events = &host_events};

static DarwinMappedFileHook mapped_file_hook;

void darwin_guest_set_mapped_file_hook(DarwinMappedFileHook hook) { mapped_file_hook = hook; }

void darwin_guest_notify_mapped_file(GuestMemory *memory, uint64_t start, uint64_t size, uint64_t offset, int fd) {
    if (mapped_file_hook && memory && memory->exec_backend && fd >= 0 && size)
        mapped_file_hook(memory->exec_backend, start, size, offset, fd);
}

void darwin_guest_set_signal_engine(const DarwinSignalEngine *engine) {
    atomic_store_explicit(&signal_engine, engine, memory_order_release);
    kernel_signal_route_all(&root.process);
}

void darwin_guest_set_engine(const DarwinGuestEngine *engine) {
    task.engine = engine;
}

// The relay of a guest process: after every signal posted to it, its signalfds look again and its
// threads that can take a signal are kicked out of their waits. It reads their masks without the
// process's SIGNAL locks: a kick too many is harmless, and a thread that unblocks a signal takes it where that
// call ends. Each guest process of the host process has its own, which ends with it
// (darwin_guest_process_free).
static void *relay_signals(void *argument) {
    DarwinGuestProcess *self = argument;
    while (!atomic_load_explicit(&self->relay_stop, memory_order_acquire)) {
        uint32_t seen = atomic_load_explicit(&self->process.signal_events, memory_order_acquire);
        kernel_signalfd_wake(&self->process);
        pthread_mutex_lock(&threads_lock);
        for (DarwinGuestThread *thread = self->threads; thread; thread = thread->next)
            if (kernel_signal_deliverable(&thread->task)) darwin_guest_kick(thread);
        pthread_mutex_unlock(&threads_lock);
        if (atomic_load_explicit(&self->relay_stop, memory_order_acquire)) break;
        __ulock_wait2(UL_COMPARE_AND_WAIT, &self->process.signal_events, seen, 0, 0);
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

// This socket carries no data. The supervisor keeps its end until it has
// observed the entire member group die. EOF can therefore only mean that
// it abandoned the group. Never signal a numeric PID or take guest locks.
static void *watch_supervisor(void *unused) {
    (void)unused;
    char byte;
    ssize_t n;
    do { n = recv(task.lifetime, &byte, 1, 0); } while (n < 0 && errno == EINTR);
    if (!n || (n < 0 && errno == ECONNRESET)) record_worker_end(REC_HOST_SUPERVISOR_LOST, 0, 125);
    else record_worker_end(REC_HOST_LIFETIME_ERROR, 0, n < 0 ? -errno : -EPROTO);
    _exit(125);
}

static int start_lifetime_watch(void) {
    pthread_t thread;
    int error = darwin_guest_create_host_thread(&thread, watch_supervisor, NULL);
    if (!error) pthread_detach(thread);
    return error;
}

int darwin_guest_watch_supervisor(int lifetime) {
    if (lifetime <= 0 || fcntl(lifetime, F_GETFD) < 0) return EBADF;
    task.lifetime = lifetime;
    task.supervisor = getppid();
    return start_lifetime_watch();
}

// Only a standalone worker can leave the root relay to process exit.
static int start_relay(DarwinGuestProcess *self) {
    atomic_store_explicit(&self->relay_stop, 0, memory_order_relaxed);
    int error = darwin_guest_create_host_thread(&self->relay, relay_signals, self);
    int detached = self == &root && !darwin_guest_local_jobs();
    if (!error && detached) pthread_detach(self->relay);
    self->relay_started = !error && !detached;
    return error;
}

static void stop_relay(DarwinGuestProcess *self) {
    if (!self->relay_started) return;
    atomic_store_explicit(&self->relay_stop, 1, memory_order_release);
    atomic_fetch_add_explicit(&self->process.signal_events, 1, memory_order_acq_rel);
    __ulock_wake(UL_COMPARE_AND_WAIT | ULF_WAKE_ALL, &self->process.signal_events, 0);
    pthread_join(self->relay, NULL);
    self->relay_started = 0;
}

// The embedding application outlives its worker. Stop both relays while
// the service can still answer a pending broker call.
void darwin_guest_stop_relays(void) {
    InstanceJobs *jobs = darwin_guest_local_jobs();
    if (!jobs) return;
    stop_relay(&root);
    if (jobs->local_relay) {
        kernel_wake_stop_relay(&shared_instance.wake);
        pthread_join(jobs->local_relay, NULL);
        jobs->local_relay = NULL;
    }
}

void darwin_guest_detach_local(void) {
    if (!darwin_guest_local_jobs()) return;
    if (root.process.instance == &shared_instance.instance) {
        guest_fd_table_close_all(&root.files);
        kernel_builtin_set_executable(&mounts.vfs, NULL);
        kernel_files_release(&root.kernel_files);
        darwin_instance_shared_detach(&shared_instance);
        root.process.instance = NULL;
    }
    root.threads = NULL;
    root.process.tasks = NULL;
    given = NULL;
}

// The guest starts with the signals ignored that the host ignored, as after execve.
static void inherit_ignored_signals(void) {
    for (int signal = 1; signal < 32; ++signal) {
        int host = darwin_linux_to_darwin_sig(signal);
        struct sigaction action;
        if (!host || host == SIGKILL || host == SIGSTOP || (engine_signals() & 1u << (host - 1))) continue;
        if (!sigaction(host, NULL, &action) && action.sa_handler == SIG_IGN)
            root.process.actions[signal - 1].handler = KERNEL_SIG_IGN;
    }
}

// A fork child: the thread that forked is the process's only one, and nothing is pending.
static void signals_after_fork(int32_t guest, int exec_handoff, uint64_t flags) {
    root.process.pid = guest;
    // The relay may have held these as the parent forked.
    kernel_signalfd_forked();
    pthread_mutex_init(&threads_lock, NULL);
    root.threads = current_thread;
    if (current_thread) {
        current_thread->next = NULL;
        current_thread->host = pthread_self();
        current_thread->tid = root.process.pid;
        kernel_task_set_tid(&current_thread->task, root.process.pid);
        kernel_cred_adopt(&current_thread->task);
        atomic_store_explicit(&current_thread->kicked, 0, memory_order_relaxed);
        if (!exec_handoff) kernel_signal_on_fork(&current_thread->task, flags);
        kernel_seccomp_after_fork(&root.process, &current_thread->task);
        kernel_task_alone(&current_thread->task);
    }
    if (flags & KERNEL_CLONE_CLEAR_SIGHAND) kernel_signal_route_all(&root.process);
    if (start_relay(&root)) _exit(125);
}

void darwin_guest_process_image(KernelProcess *process, uint64_t base, size_t size, uint64_t brk) {
    DarwinGuestProcess *self = process ? owner_of(process) : current();
    self->brk = brk;
    self->image_base = base;
    self->image_size = size;
}

void darwin_guest_image(uint64_t base, size_t size, uint64_t brk) {
    darwin_guest_process_image(NULL, base, size, brk);
}

static int64_t job_call(JobRequest request, int argument, int *output) {
    JobReply reply;
    int file;
    int error = instance_job_call(task.broker, request, argument, &reply, &file);
    if (output) *output = file;
    else if (file >= 0) close(file);
    return error ? -darwin_linux_errno(error) : reply.value;
}

// ---- Files ----------------------------------------------------------------------------------------

// A write found no reader: Linux's SIGPIPE goes to the writer (darwin_file.h).
static void broken_pipe(void) {
    kernel_signal_broken_pipe(kernel_current);
}

static int memfd_create_host(uint64_t name_addr, uint64_t flags) {
    // Allow MFD_CLOEXEC(1) | MFD_ALLOW_SEALING(2) | MFD_NOEXEC_SEAL(8) | MFD_EXEC(16).
    if (flags & ~UINT64_C(0x1b)) return -LINUX_EINVAL;
    char label[250];
    int err = guest_copy_string(current()->memory, name_addr, label, sizeof(label));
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
    return err ? err : guest_fd_add(current()->kernel_files.table, resource, (flags & 1u) ? GUEST_FD_CLOEXEC : 0);
}

// execve is core's (core/task/execve.h, refactor/35-exec-phases.md); the engine builds and replaces
// the image (DarwinGuestEngine.build, .replace). A vfork child's program starts in a new guest
// process of this host process when it runs several (kernel_inprocess_exec: the engine's
// DarwinGuestEngine.load takes `program` over); else in a host fork of this worker
// (fork_inline_exec), which goes on to the point of no return as the child.
static int64_t fork_inline_exec(KernelTask *caller, KernelFiles *files, int *ready);

static int system_root_file(const GuestFileDescription *file) {
    return file && darwin_file_owner(guest_file_resource(file)) == &task.mounts[0];
}

static int readonly_text(const ElfImage *image) {
    for (size_t i = 0; i < image->region_count; ++i)
        if ((image->regions[i].permissions & (GUEST_WRITE | GUEST_EXEC)) == (GUEST_WRITE | GUEST_EXEC)) return 0;
    return 1;
}

static void measure_platform_code(KernelProgram *program) {
    if (!program->darwin_executable.has_cdhash || !program->interpreter_file) return;

    // This measures the initial exec inputs. Libraries and later executable mappings
    // need their own provenance before the guest may claim a platform process identity.
    const ProxyFs *lower = &task.mounts[0];
    uint8_t executable[SHA256_DIGEST_BYTES], interpreter[SHA256_DIGEST_BYTES];
    program->darwin_platform_exec = readonly_text(&program->image) && readonly_text(&program->interpreter) &&
        !proxy_fs_measure_platform_code(lower, guest_file_resource(program->exec.file), executable) &&
        !proxy_fs_measure_platform_code(lower, guest_file_resource(program->interpreter_file), interpreter) &&
        kernel_program_matches_darwin_code(program, executable, interpreter);
    if (task.trace_fd >= 0)
        dprintf(task.trace_fd, "elfrun Darwin exec platform code verified=%d path=%s\n",
                program->darwin_platform_exec, program->exec.program);
}

static int prepare_program(KernelFiles *files, KernelProgram *program) {
    const DarwinHost *mach = darwin_guest_mach_host();
    if (!mach) return kernel_program_prepare(files, root.process.machine, program);
    int error = kernel_program_prepare_darwin(files, program);
#if defined(__aarch64__)
    if (!error) {
        kernel_program_verify_darwin_signer_cached(program, current()->process.instance);
        if (!program->exec.file || !mach->immutable_code ||
            !mach->immutable_code(guest_file_resource(program->exec.file)))
            program->darwin_signer_verified = 0;
    }
#endif
    if (!error && task.boot_code.verified && system_root_file(program->exec.file) &&
        system_root_file(program->interpreter_file))
        kernel_program_verify_darwin_storage(program, &task.boot_code);
    if (!error && program->darwin_macho && program->exec.file) measure_platform_code(program);
    return error;
}

#if defined(__aarch64__)
static int64_t exec_guest(KernelTask *caller, const uint64_t args[6], const DarwinSpawnRequest *set_exec) {
    KernelProgram program = {0};
    KernelFiles *files = caller->process->files;
    int64_t result = kernel_exec_copy(files, current()->memory, args[0], args[1], args[2], &program.exec);
    if (!result)
        result = root.process.machine == GUEST_AARCH64
                     ? prepare_program(files, &program)
                     : kernel_program_prepare(files, root.process.machine, &program);
    if (!result && program.darwin_macho && kernel_seccomp_mode(caller)) result = -LINUX_ENOEXEC;
    if (!result && task.engine->check && task.engine->check(&program)) result = -LINUX_ENOEXEC;
    int ready = -1;
    if (!result && kernel_vfork_active(caller->process)) result = fork_inline_exec(caller, files, &ready);
    if (!result) {
        if (set_exec && task.engine->exec_spawn) {
            result = task.engine->exec_spawn(&program, set_exec);
        } else {
            if (set_exec) result = kernel_darwin_spawn_apply(caller, set_exec);
            if (!result) {
                // Spawn and SETEXEC reach replace without kernel_execve.
                // Close only after all file actions have succeeded, so a
                // dup2 can still preserve the descriptor it was given.
                guest_fd_close_on_exec(files->table);
                result = task.engine->replace(&program);
            }
        }
    }
    if (!result) {
        // This spawn path replaces the image without going through kernel_execve.
        // No handler or alternate stack from the old image can run in the new one.
        kernel_lock_acquire(caller, KSYS_LOCK_SIGNAL);
        kernel_signal_on_exec(caller);
        kernel_lock_release(caller);
        darwin_guest_show_program(&program);
    }
    kernel_program_release(&program);
    if (ready >= 0) {
        if (result) _exit(126);
        char installed = 1;
        send(ready, &installed, sizeof(installed), MSG_NOSIGNAL);
        close(ready);
    }
    return result;
}
#endif

// The socket the parent of a host fork's vfork child waits on (fork_inline_exec), in the child.
typedef struct DarwinExec {
    int ready;
} DarwinExec;

static int exec_prepare(void *context, KernelFiles *files, KernelProgram *program) {
    (void)context;
    return root.process.machine == GUEST_AARCH64
               ? prepare_program(files, program)
               : kernel_program_prepare(files, root.process.machine, program);
}

static int exec_check(void *context, const KernelProgram *program) {
    (void)context;
    return task.engine->check && task.engine->check(program) ? -LINUX_ENOEXEC : 0;
}

static int exec_elsewhere(void *context, KernelTask *caller, KernelProgram *program, KernelFiles **files,
                          int64_t *result) {
    DarwinExec *exec = context;
    if (inprocess) {
        KernelProgram taken = *program;
        *program = (KernelProgram){0};
        int64_t started = kernel_inprocess_exec(inprocess, caller, &taken.exec, &taken);
        if (started < 0) kernel_program_release(&taken);
        // The vfork child became the new process, or ended in the table (kernel_vfork_exit): either
        // way the thread is its parent's again as the call returns (the engine's join).
        *result = started < 0 ? started : inprocess->host;
        return 1;
    }
    int64_t forked = fork_inline_exec(caller, *files, &exec->ready);
    if (forked) { // the parent's: the child's host pid, or the failure
        *result = forked;
        return 1;
    }
    *files = &root.kernel_files; // the vfork child's, which this process now has
    return 0;
}

static int exec_build(void *context, KernelTask *caller, KernelProgram *program) {
    (void)context, (void)caller;
    return task.engine->build ? task.engine->build(program) : 0;
}

static int exec_replace(void *context, KernelTask *caller, KernelProgram *program) {
    (void)context, (void)caller;
    int error = task.engine->replace(program);
    if (!error) darwin_guest_show_program(program);
    return error;
}

static const KernelExecHost exec_host = {
    .prepare = exec_prepare, .check = exec_check, .start_elsewhere = exec_elsewhere, .build = exec_build, .replace = exec_replace};

int64_t darwin_guest_execve(KernelTask *caller, const uint64_t args[6]) {
    int gate_err = posix_snapshot_freeze_gate(caller);
    if (gate_err) return gate_err;
    DarwinExec exec = {.ready = -1};
    int64_t result = kernel_execve(caller, kernel_task_files(caller), current()->memory, args, &exec_host, &exec);
    if (exec.ready >= 0) {
        // A native child was committed. A failure before its program is there ends that child,
        // while EOF releases the parent's suspended vfork call.
        if (result) _exit(126);
        char installed = 1;
        send(exec.ready, &installed, sizeof(installed), MSG_NOSIGNAL);
        close(exec.ready);
    }
    return result;
}

int darwin_guest_first_program(size_t argc, char *const argv[], size_t envc, char *const envp[],
                               KernelProgram *program) {
    *program = (KernelProgram){0};
    int error = kernel_exec_search(&root.kernel_files, argv[0], argc, argv, envc, envp, &program->exec);
    if (error) return error;
    error = root.process.machine == GUEST_AARCH64
                ? prepare_program(&root.kernel_files, program)
                : kernel_program_prepare(&root.kernel_files, root.process.machine, program);
    if (!error && program->darwin_macho && root.process.pid == 1 &&
        !(shared_instance.processes.records->flags & KERNEL_PID_TABLE_DARWIN_BOOT)) {
        int pid = kernel_ptable_darwin_start_client(&shared_instance.processes);
        if (pid < 0) {
            kernel_program_release(program);
            return pid;
        }
        // The service relay may already be listening under the initial PID 1.
        kernel_wake_rebind_pid(&shared_instance.wake);
        root.process.pid = pid;
        current_thread->tid = pid;
        kernel_task_set_tid(&current_thread->task, pid);
    }
    return error;
}

static int darwin_vfs_read_all(KernelFiles *files, const char *path, uint8_t **out_buf, size_t *out_len, size_t max_bytes) {
    *out_buf = NULL;
    *out_len = 0;
    if (!files || !path) return 0;
    KernelPath kp;
    if (kernel_path_resolve(files, KERNEL_AT_FDCWD, path, 0, &kp)) return 0;
    int ok = 0;
    if (kp.mount && kp.mount->ops && kp.mount->ops->open) {
        KernelOpened opened = {0};
        if (!kp.mount->ops->open(kp.mount->fs, kp.node, kp.rest, KOPEN_RDONLY, 0, NULL, &opened)) {
            const GuestFdResource res = opened.resource;
            size_t cap = 65536, total = 0;
            uint8_t *buf = malloc(cap);
            while (buf && total < max_bytes) {
                if (total == cap) {
                    size_t next = cap * 2;
                    if (next > max_bytes) next = max_bytes;
                    uint8_t *grown = realloc(buf, next);
                    if (!grown) { free(buf); buf = NULL; break; }
                    buf = grown;
                    cap = next;
                }
                int64_t n = 0;
                if (res.ops && res.ops->pread)
                    n = res.ops->pread(res.metadata, buf + total, cap - total, (int64_t)total);
                else if (res.ops && res.ops->read)
                    n = res.ops->read(res.metadata, buf + total, cap - total, 0);
                if (n <= 0) break;
                total += (size_t)n;
            }
            kernel_opened_release(&opened);
            if (buf && total > 0) {
                *out_buf = buf;
                *out_len = total;
                ok = 1;
            } else {
                free(buf);
            }
        }
    }
    kernel_path_release(&kp);
    return ok;
}

static void darwin_guest_stage_dock_icon(KernelFiles *files, const char *exec_path) {
    free(task.dock_icon_buf);
    task.dock_icon_buf = NULL;
    task.dock_icon_len = 0;
    atomic_store(&task.dock_icon_applied, 0);
    if (!darwin_guest_host_display() || !files || !exec_path) return;
    const char *marker = strstr(exec_path, ".app/Contents/MacOS/");
    if (!marker) return;
    size_t bundle_len = (size_t)(marker - exec_path) + 4; // include ".app"
    char plist_path[PATH_MAX];
    if (bundle_len + sizeof("/Contents/Info.plist") >= sizeof(plist_path)) return;
    memcpy(plist_path, exec_path, bundle_len);
    memcpy(plist_path + bundle_len, "/Contents/Info.plist", sizeof("/Contents/Info.plist"));
    uint8_t *plist_buf = NULL;
    size_t plist_len = 0;
    if (!darwin_vfs_read_all(files, plist_path, &plist_buf, &plist_len, 262144)) return;
    char icon_name[256];
    int has_icon = cocoa_plist_icon_file(plist_buf, plist_len, icon_name, sizeof(icon_name));
    free(plist_buf);
    if (!has_icon) return;
    char icon_path[PATH_MAX];
    int n = snprintf(icon_path, sizeof(icon_path), "%.*s/Contents/Resources/%s",
                     (int)bundle_len, exec_path, icon_name);
    if (n <= 0 || (size_t)n >= sizeof(icon_path)) return;
    (void)darwin_vfs_read_all(files, icon_path, &task.dock_icon_buf, &task.dock_icon_len, 4 * 1024 * 1024);
}

void darwin_guest_apply_dock_icon(void) {
    if (!task.dock_icon_buf || !task.dock_icon_len) return;
    if (atomic_exchange(&task.dock_icon_applied, 1)) return;
    cocoa_set_dock_icon_data(task.dock_icon_buf, task.dock_icon_len);
}

// The file systems are the host process's, built for the root: they show the root's program; another
// guest process shows what the process table has of it (core/fs/procfs.c).
void darwin_guest_show_program(const KernelProgram *program) {
    DarwinGuestProcess *self = current();
    const KernelCredentials *cred = kernel_cred_current();
    darwin_cfprefsd_prepare_home(self->process.files, cred->fsuid, cred->fsgid,
                                 program->darwin_macho, program->exec.envp, program->exec.envc,
                                 self->process.darwin.home, sizeof(self->process.darwin.home));
    kernel_darwin_set_env_meta(&self->process.darwin, program->exec.envp, program->exec.envc);
    if (self == &root) kernel_program_show(&mounts.vfs, program);
    if (program->darwin_macho) {
        if (self == &root) darwin_guest_stage_dock_icon(self->process.files, program->exec.path);
        KernelProcessTable *table = kernel_process_table(&self->process);
        if (table && self->process.pid > 0)
            kernel_ptable_set_program(table, self->process.pid, program->exec.path,
                                      program->exec.program, program->exec.argc, program->exec.argv,
                                      program->darwin_executable.uuid);
    } else {
        kernel_process_show(&self->process, &program->exec);
    }
}

// The guest's mount table: the launcher's host directories, and around them core's
// (core/fs/mount_plan.h), with the lower layer of /dev that reads the root's dev/ (darwin_devices_ops).
static int mount_file_systems(void) {
    KernelFiles *files = &root.kernel_files;
    if (kernel_files_init(files, &root.files, root.process.machine, darwin_io_hooks)) return -1;
    KernelMountPlan plan;
    KernelMountPlanDir dirs[ROOTFS_MOUNT_MAX];
    if (proxy_fs_open(task.mounts, task.broker, root.process.instance, darwin_io_hooks,
                      given ? given->root_url : NULL, &plan, dirs, &task.boot_code))
        return -1;
    if (plan.root_is_host) {
        task.devices = (KernelMount){.prefix = "/dev", .ops = &darwin_devices_ops}; // its fs: the root's mount
        plan.devices = &task.devices;
    }
    const KernelMountProcess process = {root.process.machine, root.memory, &root.files, darwin_vfs_pid,
                                        darwin_vfs_ppid};
    if (kernel_mount_table_build(&mounts, &plan, files, &process, root.process.instance)) return -1;
    kernel_files_sync(files, root.process.instance);
    if (darwin_serial_devices(&mounts.vfs.dev.serial)) return -1;
    // Fork inherits these wrappers before the host assigns a child pid. Keeping the description
    // from open also lets the instance reap it after an abrupt exit.
    mounts.vfs.shm.track_regular_opens = 1;
    mounts.vfs.proc.describe_host_fd = darwin_file_describe;
#if defined(__aarch64__)
    mounts.vfs.dev.write_console = fixed_native_console_write;
#endif
    return 0;
}

int darwin_guest_chdir(const char *path) { return kernel_files_chdir(&root.kernel_files, path); }

// The worker's standard streams, or the ones it gave (darwin_guest_set_settings), are the guest's,
// as files a snapshot records as those streams (darwin_standard_file); a closed one stays closed.
static int install_standard_streams(void) {
    for (int fd = 0; fd < 3; ++fd) {
        int host = given ? given->streams[fd] : fd;
        if (host < 0 || fcntl(host, F_GETFD) < 0) continue;
        GuestFdResource stream;
        int error = darwin_standard_file(host, fd, &stream);
        if (error) return -1;
        // guest_fd_install consumes the resource even when installation fails.
        if (darwin_guest_local_jobs()) given->streams[fd] = -1;
        if (guest_fd_install(&root.files, fd, stream, 0) < 0) return -1;
    }
    return 0;
}

int darwin_guest_init(GuestMemory *memory, DarwinGuestSpace *space, int broker, const DarwinGuestEngine *engine,
                      int restoring) {
    host_system.mem = engine->mem ? engine->mem : &darwin_guest_mem;
    host_system.task = engine->task ? engine->task : &darwin_guest_task;
    // Cleared and set in place, never built as a value: KernelProcess is over a megabyte
    // (core/task/task.h), more than a stack it may be built on holds.
    memset(&root.process, 0, sizeof(root.process));
    root.process.machine = engine->machine;
    root.process.abi = engine->abi;
    root.process.host = &host_system;
    root.process.memory = memory;
    root.process.files = &root.kernel_files;
    root.process.sockets = &root.sockets;
    root.exit_ran = 0;
    root.memory = memory;
    root.space = space;
    task.broker = broker;
    task.engine = engine;
    kernel_locks_init(&root.process.locks);
    kernel_darwin_abi_init(&root.process);
    // The worker attached its bootstrap thread before choosing the guest identity.
    if (current_thread) kernel_task_alone(&current_thread->task);
    for (size_t i = 0; i < 16; ++i)
        root.rlimits[i][0] = root.rlimits[i][1] = UINT64_MAX;
    root.rlimits[3][0] = MM_STACK_BYTES;
    root.rlimits[7][0] = root.rlimits[7][1] = GUEST_FD_LIMIT;
    guest_fd_table_init(&root.files);
    if (darwin_instance_shared_attach(&shared_instance, broker)) return -1;
    // The successful mapping lives until host process exit.
    if (task.lifetime) atomic_store_explicit(&task.history, shared_instance.instance.record, memory_order_release);
    shared_instance.unix_sockets.block = darwin_io_hooks;
    root.process.instance = &shared_instance.instance;
    root.process.pid = shared_instance.processes.self;
    if (current_thread) {
        kernel_task_set_tid(&current_thread->task, root.process.pid);
        kernel_cred_start(&current_thread->task);
    }
    memory->objects = root.process.instance->objects;
    darwin_futex_share(&root.futexes, root.process.instance->futexes);
    root.process.instance->unix_host_handle = unix_host_handle;
    root.process.instance->open_handle = open_held_handle;
    if (!restoring) kernel_wake_service_arm(&shared_instance.wake, 1);
    if (configure_egress(root.process.instance) || publish_ports(root.process.instance)) return -1;
    inherit_ignored_signals();
    kernel_process_sigchld_changed(&root.process);
    kernel_signal_route_all(&root.process);
    if (start_relay(&root)) return -1;
    // What other processes send it waits in the table, for the doorbell's relay to take.
    kernel_wake_set_receiver(&shared_instance.wake, kernel_signal_relay, &root.process);
    root.sockets = (GuestSockets){.memory = memory, .files = &root.files, .unlock = kernel_block_begin_current,
                                  .lock = kernel_block_end_current,
                                  .kernel_files = &root.kernel_files};
    host_events_init_with_fd(&root.files, darwin_io_hooks, darwin_file_poll_fd);
    darwin_files_init(&(DarwinFileHost){.table = &root.files, .block = darwin_io_hooks, .broker = broker,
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
        if (!kernel_object_live(current()->memory->objects, mapping->object)) {
            *entry = mapping->next;
            free(mapping);
        } else {
            entry = &mapping->next;
        }
    }
    char path[KERNEL_PATH_MAX];
    if (kernel_files_describe_file(&current()->kernel_files, file, path, sizeof(path))) return;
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
    int error = kernel_files_open(&current()->kernel_files, mapping->path, KOPEN_RDONLY | KOPEN_NONBLOCK, &description);
    if (error) return error;
    const GuestFdResource *file = guest_file_resource(description);
    KernelObjectKey key;
    error = kernel_object_key(current()->memory->objects, region->object, &key);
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

static const DarwinSnapshotOps darwin_snapshot_ops = {
    .save = kernel_darwin_snapshot_save,
    .restore = kernel_darwin_snapshot_restore,
    .rebase_page = darwin_cache_rebase_v5_page,
    .rebase_pages = darwin_cache_rebase_v5_pages,
};

void darwin_guest_checkpoint_save_process(KernelProcess *process, KernelSnapshotSave *save) {
    save->darwin = &darwin_snapshot_ops;
    DarwinGuestProcess *self = owner_of(process);
    save->process = &self->process;
    save->files = &self->kernel_files;
    save->proc = &mounts.vfs.proc;
    save->brk_start = self->image_base + self->image_size;
    save->brk = self->brk;
    save->mapped_file = checkpoint_mapped_file;
}

void darwin_guest_checkpoint_save(KernelSnapshotSave *save) {
    darwin_guest_checkpoint_save_process(&root.process, save);
}

void darwin_guest_checkpoint_restore(KernelSnapshotRestore *restore) {
    restore->darwin = &darwin_snapshot_ops;
    restore->process = &root.process;
    restore->files = &root.kernel_files;
    restore->proc = &mounts.vfs.proc;
    restore->block = darwin_io_hooks;
    restore->host_kinds = darwin_snapshot_files(&restore->host_kind_count);
    restore->mapped_file_handle = checkpoint_mapping_handle;
    restore->epolls = host_events_registry();
    restore->required_pid = root.process.pid;
    restore->process_host = getpid();
    if (!restore->remap && given && given->remap) restore->remap = given->remap;
}

static void watch_restored_children(void);

int darwin_guest_checkpoint_restored(void) {
    GuestFileDescription *master = NULL;
    if (!kernel_pty_attach_console(root.process.instance, &root.files, &master) && master) {
        int in_dup = fcntl(STDIN_FILENO, F_DUPFD_CLOEXEC, 3);
        int out_dup = fcntl(STDOUT_FILENO, F_DUPFD_CLOEXEC, 3);
        if (in_dup >= 0 && out_dup >= 0) {
            if (posix_pty_bridge_attach(master, in_dup, out_dup, -1)) {
                close(in_dup);
                close(out_dup);
            }
        } else {
            if (in_dup >= 0) close(in_dup);
            if (out_dup >= 0) close(out_dup);
            guest_file_release(master);
        }
    }
    kernel_wake_service_arm(&shared_instance.wake, 1);
    watch_restored_children();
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
    atomic_fetch_sub_explicit(&task.host_child_count, 1, memory_order_release);
}

// What changes task.host_children and task.child_events: the relay of the kqueue, a fork, a wait
// that collects the children. Taken after any lock of core's, and alone.
static pthread_mutex_t children_lock = PTHREAD_MUTEX_INITIALIZER;

// Host child `host` is not watched any more: a fork that failed after it was. Takes children_lock.
static void forget_host_pid(pid_t host) {
    pthread_mutex_lock(&children_lock);
    for (DarwinHostChild **entry = &task.host_children; *entry; entry = &(*entry)->next)
        if ((*entry)->host == host) {
            forget_host_child(entry);
            break;
        }
    pthread_mutex_unlock(&children_lock);
}

// The host children whose native end the kqueue reported: their zombies go. Under children_lock.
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
            atomic_fetch_add_explicit(&task.host_exits_seen, 1, memory_order_release);
        }
    } while (count > 0 || (count < 0 && errno == EINTR));
}

// XNU's waitid reports a host child's stops and continues to its native parent alone: the table
// hears of them from here (kernel_ptable_observe_child_job, which checks the record is still that
// child's). Under children_lock.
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

// The SIGCHLD the table published for `self` (KernelProcessTableHost.receive), with `holder`
// holding self's SIGNAL locks (kernel_signal_receive_children).
static void receive_child_signals(DarwinGuestProcess *self) {
    enum { LINUX_SIGCHLD = 17 };
    pthread_mutex_lock(&threads_lock);
    KernelTask *recipient = child_signal_recipient(self, LINUX_SIGCHLD);
    pthread_mutex_unlock(&threads_lock);
    kernel_signal_receive_children(&shared_instance.processes, &self->process, recipient);
}

static _Atomic int has_spawned_children;

static int collect_children_ex(int force_reap) {
    if (force_reap || atomic_load_explicit(&task.host_child_count, memory_order_acquire) > 0) {
        pthread_mutex_lock(&children_lock);
        collect_host_children();
        collect_child_jobs();
        pthread_mutex_unlock(&children_lock);
    }
    uint64_t seen = atomic_load_explicit(&task.host_exits_seen, memory_order_acquire);
    int sync = force_reap || (seen != atomic_load_explicit(&task.host_exits_imported, memory_order_acquire));
    int retry = darwin_instance_shared_import_if_needed(&shared_instance, sync);
    if (!retry) atomic_store_explicit(&task.host_exits_imported, seen, memory_order_release);
    return retry;
}

void darwin_guest_collect_children(void) {
    (void)collect_children_ex(1);
}

// A wait of the calling process found a child (process_table.h, receive). It takes the process's
// SIGNAL locks, which it holds to the end of the call, as one that delivers a signal: a wait that
// finds the mailbox empty because the relay took it returns once the signal is posted.
void darwin_guest_receive_child_signals(void) {
    if (!kernel_current) return;
    kernel_lock_acquire(kernel_current, KSYS_LOCK_SIGNAL);
    receive_child_signals(current());
}

static _Atomic int child_relay_quiesce;
static _Atomic int child_relay_in_flight;

void darwin_guest_quiesce_relays(int enable) {
    if (enable) {
        atomic_store_explicit(&child_relay_quiesce, 1, memory_order_seq_cst);
        while (atomic_load_explicit(&child_relay_in_flight, memory_order_acquire) > 0) sched_yield();
    } else {
        atomic_store_explicit(&child_relay_quiesce, 0, memory_order_release);
    }
}

// The doorbell's relay: for each guest process of the host process, under its SIGNAL locks.
int darwin_guest_service_children(void) {
    if (atomic_load_explicit(&child_relay_quiesce, memory_order_acquire)) return -1;
    atomic_fetch_add_explicit(&child_relay_in_flight, 1, memory_order_acq_rel);
    if (atomic_load_explicit(&child_relay_quiesce, memory_order_acquire)) {
        atomic_fetch_sub_explicit(&child_relay_in_flight, 1, memory_order_release);
        return -1;
    }
    // One doorbell serves Mach, pipes, signals and child events. Check
    // `death_epoch` in shared memory lock-free unless a native child exit
    // just happened in this worker; only coalesce local kqueue/waitid polling
    // while live host children remain.
    int retry_ms = -1;
    if (shared_instance.processes.self == 1 || atomic_load(&has_spawned_children) ||
        atomic_load_explicit(&task.host_child_count, memory_order_acquire) > 0 ||
        atomic_load_explicit(&task.host_exits_seen, memory_order_acquire) !=
            atomic_load_explicit(&task.host_exits_imported, memory_order_acquire)) {
        int has_live_children = atomic_load_explicit(&task.host_child_count, memory_order_acquire) > 0;
        int pending_host_exit = atomic_load_explicit(&task.host_exits_seen, memory_order_acquire) !=
            atomic_load_explicit(&task.host_exits_imported, memory_order_acquire);
        // The host's clock, not the guest's: a restore moves the guest's (core/task/clock.h, its
        // offset), and a time this relay took before it then held every scan back for as long as
        // the host had been up beyond the snapshot's guest time (minutes, after a browser page's
        // snapshot), with the end of a restored child unseen meanwhile.
        int64_t now = has_live_children && !pending_host_exit ? host_clock_monotonic_ns() : 0;
        if (!has_live_children || pending_host_exit || now >= atomic_load(&task.child_rescan_ns)) {
            if (has_live_children) atomic_store(&task.child_rescan_ns, now + 20000000LL); // 20ms coalesce
            if (collect_children_ex(0)) retry_ms = 5;
        } else {
            (void)darwin_instance_shared_import_if_needed(&shared_instance, 0);
            retry_ms = 20;
        }
    }
    // A process that leaves the list meanwhile is not freed before this pass ends
    // (darwin_guest_process_free waits for `relaying`).
    pthread_mutex_lock(&threads_lock);
    ++relaying;
    DarwinGuestProcess *self = processes;
    pthread_mutex_unlock(&threads_lock);
    while (self) {
        if (!atomic_load_explicit(&self->process.freezing, memory_order_acquire)) {
            KernelTask holder = {.process = &self->process};
            kernel_lock_acquire(&holder, KSYS_LOCK_SIGNAL);
            if (!atomic_load_explicit(&self->process.freezing, memory_order_acquire))
                receive_child_signals(self);
            kernel_lock_release(&holder);
        }
        pthread_mutex_lock(&threads_lock);
        self = self->next;
        pthread_mutex_unlock(&threads_lock);
    }
    pthread_mutex_lock(&threads_lock);
    --relaying;
    pthread_mutex_unlock(&threads_lock);
    atomic_fetch_sub_explicit(&child_relay_in_flight, 1, memory_order_release);
#if defined(__aarch64__)
    fixed_native_poll_mach_locked();
#endif
    return retry_ms;
}

int darwin_guest_wait_children(KernelTask *waiter, _Atomic uint32_t *events, uint32_t seen) {
    // The relay imports an end the supervisor saw and wakes the word (notify), and a signal for
    // `waiter` kicks it, which ends the host wait: the timeout only bounds a missed wake.
    enum { RECHECK_MS = 100 };
    // A guest thread sleeps without the locks of its system call (kernel_block_begin); a worker
    // thread of its own (a relay) has no task and holds none.
    int result = 0;
    kernel_block_begin_current();
    while (atomic_load(events) == seen) {
        if (waiter && kernel_signal_deliverable(waiter)) {
            result = -LINUX_EINTR;
            break;
        }
        // A synchronous channel call (notably FUSE) may be waiting for a
        // daemon on this same worker pool. The request is already published.
        kernel_sched_lend_worker(kernel_current);
        darwin_instance_wait_word(events, seen, RECHECK_MS);
        if (!waiter) break;
    }
    kernel_block_end_current();
    return result;
}

static int compare_darwin_regions(const void *left, const void *right) {
    const GuestRegion *a = left, *b = right;
    if (a->start.value < b->start.value) return -1;
    return a->start.value > b->start.value;
}

static void darwin_regions_sort_and_index(GuestMemory *memory) {
    if (!memory || memory->region_root) return;
    if (memory->region_count > 1)
        qsort(memory->regions, memory->region_count, sizeof(*memory->regions), compare_darwin_regions);
    int ordered = 1;
    for (size_t i = 0; i < memory->region_count; ++i) {
        if (!memory->regions[i].size ||
            (i && memory->regions[i - 1].start.value + memory->regions[i - 1].size > memory->regions[i].start.value)) {
            ordered = 0;
            break;
        }
    }
    memory->regions_indexed = ordered;
}

static void darwin_regions_insert_sorted(GuestMemory *memory, GuestRegion region) {
    if (!memory->regions_indexed || !region.size) {
        memory->regions[memory->region_count++] = region;
        darwin_regions_sort_and_index(memory);
        return;
    }
    size_t low = 0, high = memory->region_count;
    while (low < high) {
        size_t mid = low + (high - low) / 2;
        if (memory->regions[mid].start.value < region.start.value) low = mid + 1;
        else high = mid;
    }
    if ((low > 0 && memory->regions[low - 1].start.value + memory->regions[low - 1].size > region.start.value) ||
        (low < memory->region_count && region.start.value + region.size > memory->regions[low].start.value)) {
        memory->regions[memory->region_count++] = region;
        memory->regions_indexed = 0;
        return;
    }
    if (low < memory->region_count)
        memmove(&memory->regions[low + 1], &memory->regions[low],
                (memory->region_count - low) * sizeof(*memory->regions));
    memory->regions[low] = region;
    memory->region_count++;
    memory->regions_indexed = 1;
}

void darwin_guest_after_fork_ready(void) {
    atomic_store_explicit(&child_relay_quiesce, 0, memory_order_relaxed);
    atomic_store_explicit(&child_relay_in_flight, 0, memory_order_relaxed);
    GuestMemory *memory = current()->memory;
    DarwinGuestSpace *space = current()->space;
    if (memory->region_root && !guest_regions_reserve(memory, memory->region_count)) _exit(125);
    size_t retained = 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = *guest_region_at(memory, i);
        if (!(region.permissions & GUEST_DONTFORK)) {
            memory->regions[retained++] = region;
            continue;
        }
        exec_invalidate(memory, region.start.value, region.size);
        int err = space ? darwin_space_unmap(space, (void *)(uintptr_t)region.start.value, region.size)
                        : munmap(guest_memory_data(memory, region.start.value), region.size);
        if (err) _exit(125);
    }
    memory->region_count = retained;
    darwin_regions_sort_and_index(memory);
    kernel_wake_set_receiver(&shared_instance.wake, kernel_signal_relay, &root.process);
    kernel_wake_service_arm(&shared_instance.wake, 1);
}

static void *relay_child_events(void *argument) {
    struct pollfd ready = {.fd = (int)(intptr_t)argument, .events = POLLIN};
    for (;;) {
        int count = poll(&ready, 1, -1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 || !(ready.revents & POLLIN)) return NULL;
        pthread_mutex_lock(&children_lock);
        collect_host_children();
        pthread_mutex_unlock(&children_lock);
        // A real exit takes precedence over batching. The native parent
        // reaps here, the supervisor still supplies the guest exit status.
        atomic_store(&task.child_rescan_ns, 0);
        kernel_wake_ring_self(&shared_instance.wake);
    }
}

// The kqueue of the host processes' ends, and the relay that reads it, made at the first watch.
// Under children_lock.
static int child_events_locked(void) {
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
    return 0;
}

// Watches host child `host`, guest process `guest` with record `identity`, for its native end.
// Under children_lock.
static int watch_locked(pid_t host, int32_t guest, uint64_t identity) {
    int error = child_events_locked();
    if (error) return error;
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
    atomic_fetch_add_explicit(&task.host_child_count, 1, memory_order_release);
    return 0;
}

static int watch_host_child(pid_t host, int32_t guest, uint64_t identity) {
    pthread_mutex_lock(&children_lock);
    int error = watch_locked(host, guest, identity);
    pthread_mutex_unlock(&children_lock);
    return error;
}

// The children a restore gave this process in host processes of their own: a session snapshot's
// other members (refactor/11-snapshot.md, "Darwin 上恢复的子进程的结束"), which the supervisor started, not
// this worker. Their ends are the supervisor's to attest and this worker's to import, as a fork's
// (darwin_instance_shared_import), but no native child event says when: the kqueue watches their
// host processes as well (no zombie of theirs is this worker's to dispose of, collect_host_children
// finds none), so that the end of one rings the relay, which imports it and wakes the parent's
// waits. One that has ended already rings it at once. Where the host refuses the watch, the
// relay's next pass imports the end (service_instance).
static void watch_restored_children(void) {
    KernelProcessTable *table = &shared_instance.processes;
    int32_t ids[32], after = 0;
    int count, children = 0, ended = 0;
    while ((count = kernel_ptable_list(table, after, 0, ids, 32)) > 0) {
        for (int i = 0; i < count; ++i) {
            KernelPidRecord record;
            if (kernel_ptable_get(table, ids[i], &record) || record.parent != root.process.pid || !record.host ||
                record.host == getpid() || record.state == KERNEL_PID_ZOMBIE)
                continue;
            ++children;
            pthread_mutex_lock(&children_lock);
            int error = child_events_locked();
            if (!error) {
                struct kevent change;
                EV_SET(&change, (uintptr_t)record.host, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
                if (kevent(task.child_events, &change, 1, NULL, 0, NULL) && errno == ESRCH) ended = 1;
            }
            pthread_mutex_unlock(&children_lock);
        }
        after = ids[count - 1];
    }
    if (!children) return;
    // The relay scans for this process's children from now on, as after a fork.
    atomic_store(&has_spawned_children, 1);
    if (ended) {
        atomic_store(&task.child_rescan_ns, 0);
        kernel_wake_ring_self(&shared_instance.wake);
    }
}

// fork, with every host signal blocked around it (`*mask` the mask before; the child restores it
// once it is set up) and the engine's state made one a fork can copy. In the child, the kqueue
// and the watches are the parent's: it has no host children.
static pid_t fork_host_child(sigset_t *mask) {
    if (!darwin_host_abilities()->create_processes) {
        errno = ENOSYS;
        return -1;
    }
    sigset_t all;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, mask);
    // The host's own locks, which another thread may hold, are whole in the child: they are held
    // across the fork, in the order they are taken (core's locks, which the caller holds, come first;
    // the engine's last).
    pthread_mutex_lock(&children_lock);
    pthread_mutex_lock(&threads_lock);
    darwin_instance_shared_before_fork();
    if (task.engine->before_fork) task.engine->before_fork();
    kernel_file_locks_before_fork();
    kernel_epoll_before_fork(host_events_registry());
    pid_t pid = fork();
    int error = errno;
    // fork copies descriptors, but not the thread blocked on the lifetime socket.
    if (!pid && task.lifetime && start_lifetime_watch()) _exit(125);
    // Restore scheduling before rebuilding the child's memory and engine.
    if (!pid && darwin_guest_host_display()) darwin_gui_fork_main();
    if (pid) {
        kernel_epoll_after_fork_parent(host_events_registry());
        kernel_file_locks_after_fork_parent();
    }
    if (task.engine->after_fork) task.engine->after_fork(!pid);
    if (!pid) {
        memset(&threads_lock, 0, sizeof(threads_lock));
        memset(&children_lock, 0, sizeof(children_lock));
        pthread_mutex_init(&threads_lock, NULL);
        pthread_mutex_init(&children_lock, NULL);
        darwin_instance_shared_forked();
        relaying = 0;
        task.child_events = -1;
        atomic_store(&task.child_rescan_ns, 0);
        while (task.host_children) forget_host_child(&task.host_children);
        atomic_store_explicit(&task.host_child_count, 0, memory_order_relaxed);
        atomic_store_explicit(&task.host_exits_seen, 0, memory_order_relaxed);
        atomic_store_explicit(&task.host_exits_imported, 0, memory_order_relaxed);
    } else {
        darwin_instance_shared_after_fork_parent();
        pthread_mutex_unlock(&threads_lock);
        pthread_mutex_unlock(&children_lock);
        pthread_sigmask(SIG_SETMASK, mask, NULL);
    }
    errno = error;
    return pid;
}

static uint64_t usage_ns(struct timeval time) {
    return (uint64_t)time.tv_sec * UINT64_C(1000000000) + (uint64_t)time.tv_usec * 1000;
}

static struct timeval usage_time(uint64_t ns) {
    return (struct timeval){.tv_sec = (time_t)(ns / 1000000000), .tv_usec = (suseconds_t)(ns / 1000 % 1000000)};
}

static int copy_guest_value(uint64_t address, void *value, size_t size, int writing) {
    if (guest_memory_piece_prefix(current()->memory, (GuestAddress){address}, size, writing ? GUEST_WRITE : GUEST_READ) != size)
        return -14;
    void *guest = guest_memory_data(current()->memory, address);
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

// Whether core/mm keeps the guest's memory (window_memory.h), and its MmSpace then.
static int memory_managed(void) { return current()->space && darwin_space_managed(current()->space); }
static MmSpace memory_space(void) { return darwin_space_mm(current()->space); }

static int64_t managed_map(void *space, const uint64_t args[6], const MmSource *source) {
    return mm_map(space, args, source);
}

static int64_t map_managed_guest(GuestFileDescription *file, const uint64_t args[6]) {
    MmSpace space = memory_space();
    if (args[3] & LINUX_MAP_ANONYMOUS) return mm_map(&space, args, NULL);
    const GuestFdResource *resource = guest_file_resource(file);
    MmFileMap call = {&space, managed_map, mm_file_mapping(file, args[5])};
    if (resource->ops && resource->ops->mmap) return resource->ops->mmap(resource->metadata, args, mm_map_backing, &call);
    if (kernel_tmpfs_is_memfd(resource) || kernel_tmpfs_is_darwin_shm(resource))
        return kernel_tmpfs_object_map(resource, args, mm_map_backing, &call);
    const void *pack_bytes;
    size_t pack_size;
    if (!kernel_imagefs_contents(resource, &pack_bytes, &pack_size)) {
        MmSource copy = {.host_file = -1, .contents = pack_bytes, .length = pack_size};
        return mm_map_backing(&call, args, &copy);
    }
    if (kernel_imagefs_is_file(resource)) {
        unsigned char *slice = NULL;
        size_t slice_len = 0;
        int err = kernel_imagefs_read_slice(resource, args[5], (size_t)args[1], &slice, &slice_len);
        if (err) return err;
        uint64_t zero_off[6] = {args[0], args[1], args[2], args[3], args[4], 0};
        MmSource copy = {.host_file = -1, .contents = slice, .length = slice_len};
        int64_t res = mm_map_backing(&call, zero_off, &copy);
        free(slice);
        return res;
    }
    // A FUSE passthrough open maps the file that serves its I/O, not the FUSE
    // descriptor itself. Keep the guest descriptor for path and snapshot bookkeeping.
    const GuestFdResource *host = guest_resource_host_file(resource);
    int fd = darwin_file_mappable(host);
    uint64_t at[6] = {args[0], args[1], args[2], args[3], args[4], args[5]};
    if (fd < 0 && resource->ops && resource->ops->memory_object) {
        int64_t handle;
        uint64_t end = args[5] > UINT64_MAX - args[1] ? UINT64_MAX : args[5] + args[1];
        uint64_t capacity, identity;
        int error = resource->ops->memory_object(resource->metadata, end, &at[5], &handle, &capacity, &identity);
        if (error) return error;
        // MAP_SHARED futexes on an ordinary tmpfs file are keyed by the
        // backing inode and offset, including a reader's read-only mapping.
        int access = resource->ops->get_flags ? resource->ops->get_flags(resource->metadata) & O_ACCMODE : O_RDWR;
        if (access == O_WRONLY) return -LINUX_EACCES;
        MmSource source = {.host_file = handle, .writable = access == O_RDWR,
                           .shared_no_write = access == O_RDONLY, .object = kernel_object_tmpfs_key(identity)};
        return mm_map_backing(&call, at, &source);
    }
    if (fd < 0) return -LINUX_ENODEV;
    struct stat status;
    if (fstat(fd, &status)) return -darwin_linux_errno(errno);
    if (!S_ISREG(status.st_mode)) return -LINUX_ENODEV;
    int mode = fcntl(fd, F_GETFL);
    if (mode < 0) return -darwin_linux_errno(errno);
    if ((mode & O_ACCMODE) == O_WRONLY) return -LINUX_EACCES;
    MmSource source = {.host_file = fd, .writable = (mode & O_ACCMODE) == O_RDWR,
                       .immutable_file = host->immutable_data != 0};
    if ((args[3] & 0x0f) == 2) return mm_map_backing(&call, args, &source);
    if (!source.writable && (args[2] & 2)) return -LINUX_EACCES;
    source.shared_no_write = !source.writable;
    if (current()->memory->objects)
        source.object = (KernelObjectKey){.kind = KERNEL_OBJECT_HOST_FILE, .key = {status.st_dev, status.st_ino}};
    int64_t mapped = mm_map_backing(&call, args, &source);
    if (mapped >= 0 && current()->memory->objects)
        remember_snapshot_mapping(resource, kernel_object_lookup(current()->memory->objects, &source.object));
    return mapped;
}

int darwin_guest_file(int fd) {
    const GuestFdResource *file = guest_fd_get(kernel_task_files(kernel_current)->table, fd);
    return file ? darwin_file_mappable(file) : -1;
}

int darwin_guest_lower_file(int fd) {
    const GuestFdResource *file = guest_fd_get(&current()->files, fd);
    return file && darwin_file_owner(file) == &task.mounts[0];
}

struct DarwinCacheSeed **darwin_guest_cache_seed(const GuestMemory *memory) {
    // A standalone worker owns one host address space until _exit. The
    // address-space write lock serializes cache installation against fork.
    if (inprocess || memory != root.memory || !darwin_host_abilities()->owns_process) return NULL;
    return &root.cache_seed;
}

int darwin_guest_trace_fd(void) { return task.trace_fd; }

int darwin_guest_root_device_status(uint64_t *status) {
    RootfsRequest request = {.query = ROOTFS_ROOT_DEVICE_STATUS,
                             .nodes = {{-1, 0}, {-1, 0}}};
    RootfsReply reply;
    int file;
    int error = rootfs_call(task.broker, &request, &reply, &file);
    if (!error) *status = reply.root_device_status;
    return -error;
}

int darwin_guest_sandbox_builtin(const char *name, uint8_t *output, size_t *size) {
    // Open the configured lower root directly, even if the guest has an overlay.
    const RootfsRequest request = {
        .query = ROOTFS_OPEN, .nodes = {{-1, 0}, {-1, 0}},
        .paths = {"System/Library/KernelCollections/BootKernelExtensions.kc", ""},
        .flags = KOPEN_NOFOLLOW | KOPEN_NONBLOCK,
    };
    RootfsReply reply;
    int fd;
    int error = rootfs_call(task.broker, &request, &reply, &fd);
    if (error) return -error;
    struct stat status;
    void *mapped = MAP_FAILED;
    size_t length = 0;
    if (fd >= 0 && !fstat(fd, &status) && S_ISREG(status.st_mode) && status.st_size > 0 &&
        (uint64_t)status.st_size <= SIZE_MAX) {
        length = (size_t)status.st_size;
        mapped = mmap(NULL, length, PROT_READ, MAP_PRIVATE, fd, 0);
    }
    if (fd >= 0) close(fd);
    if (mapped == MAP_FAILED) return -LINUX_EIO;
    const uint8_t *collection;
    size_t collection_size;
    int result = darwin_macho_sandbox_collection(mapped, length, &collection, &collection_size);
    if (!result) result = darwin_sandbox_builtin_profile(collection, collection_size, name, output, size);
    munmap(mapped, length);
    return result;
}

static int64_t map_guest_backing(void *context, const uint64_t args[6], const MmSource *source) {
    GuestFileDescription *file = context;
    DarwinMapping mapping = {.fd = -1};
    size_t mask = current()->memory->page_size - 1;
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

    const GuestFdResource *res = guest_file_resource(file);
    const void *pack_copy = NULL;
    size_t pack_copy_size = 0;
    uint64_t pack_file_offset = args[5];
    KernelObjectKey backing = {0};

    if (!is_anon) {
        if (!source && !res) return -LINUX_EBADF;
        if (!source && !kernel_imagefs_contents(res, &pack_copy, &pack_copy_size)) {
            if (is_shared && (args[2] & 2u)) return -LINUX_EACCES;
            is_anon = 1;
            is_shared = 0;
            mapping.fd = -1;
            mapping.offset = 0;
        }
    }
    if (!is_anon) {
        const void *pack_bytes = NULL;
        size_t pack_size = 0;
        if (!source && (!kernel_imagefs_contents(res, &pack_bytes, &pack_size) || kernel_imagefs_is_file(res))) {
            unsigned char *slice = NULL;
            size_t slice_len = 0;
            int from_slice = 0;
            if (!pack_bytes && kernel_imagefs_is_file(res)) {
                int err = kernel_imagefs_read_slice(res, args[5], size, &slice, &slice_len);
                if (err) return err;
                from_slice = 1;
            }
            if (is_shared && (args[2] & 2u)) { free(slice); return -LINUX_EACCES; }
            if (is_fixed_noreplace && !mm_range_free(current()->memory, args[0], size)) { free(slice); return -LINUX_EEXIST; }
            void *dest = NULL;
            if (is_fixed || is_fixed_noreplace) {
                int64_t r = change_guest_memory(args[0], size, 3u, MEMORY_REPLACE, NULL);
                if (r) { free(slice); return r; }
                dest = (void *)(uintptr_t)args[0];
            } else {
                GuestRegion *regions = current()->memory->region_count < SIZE_MAX / sizeof(GuestRegion) - 1
                    ? guest_regions_reserve(current()->memory, current()->memory->region_count + 1) : NULL;
                if (!regions) { free(slice); return -LINUX_ENOMEM; }
                current()->memory->regions = regions;
                dest = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
                if (dest == MAP_FAILED) { free(slice); return -darwin_linux_errno(errno); }
                unsigned permissions = guest_permissions(args[2]) | GUEST_ANONYMOUS;
                darwin_regions_insert_sorted(current()->memory, (GuestRegion){
                    .start = {(uintptr_t)dest}, .size = size, .permissions = permissions,
                });
            }
            if (from_slice) {
                if (slice_len) memcpy(dest, slice, slice_len < size ? slice_len : size);
                free(slice);
            } else if (args[5] < pack_size) {
                size_t avail = pack_size - (size_t)args[5];
                size_t copy = avail < size ? avail : size;
                memcpy(dest, (const unsigned char *)pack_bytes + args[5], copy);
            }
            if (is_fixed || is_fixed_noreplace) {
                if (args[2] != 3u) change_guest_memory(args[0], size, args[2], MEMORY_PROTECT, NULL);
            } else {
                int prot = darwin_protection(args[2]);
                if (prot != (PROT_READ | PROT_WRITE)) mprotect(dest, size, prot);
            }
            return (intptr_t)dest;
        }
        mapping.fd = source ? (int)source->host_file : darwin_file_mappable(guest_resource_host_file(res));
        mapping.offset = args[5];
        // A file whose bytes are a memory object (a tmpfs file) maps the object, a file of the
        // host's, by what the guest's open file allows.
        int object_access = source ? (source->writable ? O_RDWR : O_RDONLY) : -1;
        if (mapping.fd < 0 && res && res->ops && res->ops->memory_object && res->ops->get_flags) {
            int64_t handle;
            uint64_t capacity, inode;
            uint64_t at = args[5];
            int error = res->ops->memory_object(res->metadata, args[5] + size, &at, &handle, &capacity, &inode);
            if (error) return error;
            mapping.fd = (int)handle;
            mapping.offset = at;
            backing = kernel_object_tmpfs_key(inode);
            object_access = res->ops->get_flags(res->metadata) & O_ACCMODE;
        }
        if (mapping.fd < 0) return -LINUX_ENODEV;
        struct stat info;
        if (fstat(mapping.fd, &info)) return -darwin_linux_errno(errno);
        // macOS POSIX shared memory descriptors (shm_open / DTYPE_PSXSHM) report st_mode == 0
        // (S_IFMT == 0) rather than S_IFREG. Allow them for internal MmSource shared mappings.
        if (!S_ISREG(info.st_mode) && !(source && (info.st_mode & S_IFMT) == 0))
            return -LINUX_ENODEV;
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
        if (source) {
            unsigned requested = guest_permissions(args[2]) & (args[2] & 1 ? ~0u : ~(unsigned)GUEST_READ);
            if (requested & source->forbidden_access) return -LINUX_EACCES;
            mapping.restrictions = (source->forbidden_access << GUEST_MAY_NOT_SHIFT) | source->mapping_flags;
        }
        if (is_shared && (acc == O_RDONLY || (source && source->shared_no_write)))
            mapping.restrictions |= GUEST_SHARED_NO_WRITE;
    }

    if (is_fixed_noreplace && !mm_range_free(current()->memory, args[0], size)) return -LINUX_EEXIST;
    if (current()->process.darwin.platform_code != DARWIN_PLATFORM_CODE_UNKNOWN && (args[2] & 4)) {
        const ProxyFs *lower = &task.mounts[0];
        int readonly = !is_shared && !source && res && !(args[2] & 2) && darwin_file_owner(res) == lower;
        int cache_probe = 0;
#if defined(__aarch64__)
        // Stock dyld probes each cache file with a private RX view of its first page.
        cache_probe = readonly && args[2] == 5 && !args[5] && size == current()->memory->page_size &&
                      darwin_shared_cache_platform_header(mapping.fd, size);
#endif
        if (!cache_probe && (!readonly || proxy_fs_verify_platform_text(lower, res, mapping.offset, size)))
            kernel_darwin_set_platform_code(&current()->process, DARWIN_PLATFORM_CODE_UNKNOWN);
    }
    // Anonymous shared mappings need an identity inherited across fork.
    if (is_anon) backing.kind = KERNEL_OBJECT_ANONYMOUS;
    else if (source) backing = source->object;
    if (is_shared && current()->memory->objects && backing.kind != KERNEL_OBJECT_NONE) {
        int error = kernel_object_get(current()->memory->objects, &backing, &mapping.object);
        if (error) return error;
    }
    uint64_t map_prot = pack_copy ? 3u : args[2];
    if (is_fixed || is_fixed_noreplace) {
        enum MemoryChange mc = is_shared ? MEMORY_REPLACE_SHARED : MEMORY_REPLACE;
        int64_t result = change_guest_memory(args[0], size, map_prot, mc, &mapping);
        if (result) kernel_objects_unlisted(current()->memory, mapping.object);
        if (result) return result;
        if (pack_copy) {
            if (pack_file_offset < pack_copy_size) {
                size_t avail = pack_copy_size - (size_t)pack_file_offset;
                memcpy((void *)(uintptr_t)args[0], (const unsigned char *)pack_copy + pack_file_offset,
                       avail < size ? avail : size);
            }
            if (map_prot != args[2]) change_guest_memory(args[0], size, args[2], MEMORY_PROTECT, NULL);
        } else if (!is_anon && !is_shared && mapping.fd >= 0 && (args[2] & (4 | 2)) == 4) {
            darwin_guest_notify_mapped_file(current()->memory, args[0], size, mapping.offset, mapping.fd);
        }
        return (int64_t)args[0];
    }

    int flags = (is_shared ? MAP_SHARED : MAP_PRIVATE) | (is_anon ? MAP_ANON : 0);
    GuestRegion *regions = current()->memory->region_count < SIZE_MAX / sizeof(GuestRegion) - 1
        ? guest_regions_reserve(current()->memory, current()->memory->region_count + 1) : NULL;
    if (!regions) {
        kernel_objects_unlisted(current()->memory, mapping.object);
        return -LINUX_ENOMEM;
    }
    current()->memory->regions = regions;
    void *hint = is_anon ? (void *)(uintptr_t)args[0] : NULL;
    void *address = MAP_FAILED;
    if (current()->memory->fixed_backing && current()->memory->fixed_end) {
        mach_vm_address_t target = (uintptr_t)hint >= current()->memory->fixed_end ? (uintptr_t)hint :
                                   current()->memory->fixed_end;
        if (mach_vm_map(mach_task_self(), &target, size, 0, VM_FLAGS_ANYWHERE, MEMORY_OBJECT_NULL, 0,
                        FALSE, VM_PROT_NONE, VM_PROT_ALL, VM_INHERIT_COPY) == KERN_SUCCESS) {
            address = mmap((void *)(uintptr_t)target, size, darwin_protection(map_prot), flags | MAP_FIXED,
                           mapping.fd, (off_t)mapping.offset);
            if (address == MAP_FAILED) {
                int saved = errno;
                mach_vm_deallocate(mach_task_self(), target, size);
                errno = saved;
            }
        } else {
            errno = ENOMEM;
        }
    } else {
        address = mmap(hint, size, darwin_protection(map_prot), flags, mapping.fd, (off_t)mapping.offset);
    }
    if (address == MAP_FAILED) {
        int error = errno;
        kernel_objects_unlisted(current()->memory, mapping.object);
        return -darwin_linux_errno(error);
    }
    if (pack_copy) {
        if (pack_file_offset < pack_copy_size) {
            size_t avail = pack_copy_size - (size_t)pack_file_offset;
            memcpy(address, (const unsigned char *)pack_copy + pack_file_offset, avail < size ? avail : size);
        }
        if (map_prot != args[2]) mprotect(address, size, darwin_protection(args[2]));
    }
    unsigned permissions = guest_permissions(args[2]) | mapping.restrictions |
                           (is_anon ? GUEST_ANONYMOUS : 0) | (is_shared ? GUEST_SHARED : 0);
    darwin_regions_insert_sorted(current()->memory, (GuestRegion){
        .start = {(uintptr_t)address}, .size = size, .permissions = permissions,
        .object = mapping.object, .offset = mapping.offset,
    });
    kernel_object_mapping_added(current()->memory, mapping.object, permissions);
    // A new view of a shared object can write code the engine translated from another view.
    if (is_shared) exec_invalidate(current()->memory, (uintptr_t)address, size);
    else if (!is_anon && mapping.fd >= 0 && (args[2] & (4 | 2)) == 4)
        darwin_guest_notify_mapped_file(current()->memory, (uintptr_t)address, size, mapping.offset, mapping.fd);
    return (intptr_t)address;
}

int64_t darwin_guest_map_shared_object(const MmSource *source, uint64_t offset, uint64_t size, unsigned protection) {
    const uint64_t args[6] = {0, size, protection, 1, UINT64_MAX, offset};
    // Mach and IOSurface imports bypass the mmap syscall dispatcher. They
    // replace the same region list as mmap/munmap on other guest threads.
    KernelTask *task = kernel_current;
    unsigned held = task ? kernel_lock_widen(task, KSYS_LOCK_MM_WRITE) : 0;
    int64_t mapped;
    if (memory_managed()) {
        MmSpace space = memory_space();
        mapped = mm_map(&space, args, source);
    } else {
        mapped = map_guest_backing(NULL, args, source);
    }
    if (task) kernel_lock_narrow(task, held);
    return mapped;
}

static int64_t map_guest(GuestFileDescription *file, const uint64_t args[6]) {
    const GuestFdResource *resource = guest_file_resource(file);
    if (resource && resource->ops && resource->ops->mmap)
        return resource->ops->mmap(resource->metadata, args, map_guest_backing, file);
    if (resource && (kernel_tmpfs_is_memfd(resource) || kernel_tmpfs_is_darwin_shm(resource)))
        return kernel_tmpfs_object_map(resource, args, map_guest_backing, file);
    return map_guest_backing(file, args, NULL);
}

static GuestRegion region_slice(GuestRegion region, uint64_t start, uint64_t size) {
    if (kernel_object_valid(region.object)) region.offset += start - region.start.value;
    region.start.value = start;
    region.size = size;
    return region;
}

static int64_t change_guest_memory(uint64_t start, uint64_t size, uint64_t protection, enum MemoryChange change,
                                   const DarwinMapping *mapping) {
    size_t mask = current()->memory->page_size - 1;
    if ((start & mask) || size > SIZE_MAX - mask) return -22;
    if (!size) return change == MEMORY_PROTECT ? 0 : -22;
    if (!can_protect(protection)) return -13;
    size = (size + mask) & ~mask;
    if (size > UINT64_MAX - start) return -22;
    uint64_t end = start + size;
    if (start < current()->image_base + current()->image_size && current()->image_base < end) {
        if (change != MEMORY_PROTECT) return -22;
    }
    int is_replace = (change == MEMORY_REPLACE || change == MEMORY_REPLACE_SHARED);
    int split_main_stack = 0;
    GuestMemory without_stack = *current()->memory;
    without_stack.stack.size = 0;
    if (is_replace) {
        if (!start) return -LINUX_EINVAL;
        if (current()->memory->stack.size &&
            start < current()->memory->stack.start.value + current()->memory->stack.size &&
            end > current()->memory->stack.start.value)
            split_main_stack = 1;
    } else {
        if (guest_memory_piece_prefix(&without_stack, (GuestAddress){start}, size, 0) != size)
            return -12;
    }
    size_t count = current()->memory->region_count;
    // Fast path for indexed host-space exact single-region mprotect/munmap:
    // avoids allocating and copying thousands of GuestRegions on PartitionAlloc/V8 churn.
    if (!is_replace && current()->memory->regions_indexed && !current()->memory->region_root && count > 0) {
        size_t low = 0, high = count;
        while (low < high) {
            size_t mid = low + (high - low) / 2;
            const GuestRegion *r = &current()->memory->regions[mid];
            if (r->start.value + r->size <= start) low = mid + 1;
            else high = mid;
        }
        if (low < count) {
            GuestRegion *r = &current()->memory->regions[low];
            if (r->start.value == start && r->size == size) {
                if (change == MEMORY_PROTECT) {
                    unsigned access = guest_permissions(protection);
                    unsigned requested = access & (protection & 1 ? ~0u : ~(unsigned)GUEST_READ);
                    unsigned forbidden = requested << GUEST_MAY_NOT_SHIFT;
                    if (access & GUEST_WRITE) forbidden |= GUEST_SHARED_NO_WRITE;
                    if (protection) forbidden |= GUEST_NO_ACCESS;
                    if (protection & 4) forbidden |= GUEST_NO_EXEC;
                    if (r->permissions & forbidden) return -LINUX_EACCES;
                    unsigned new_perms = (r->permissions & ~(GUEST_READ | GUEST_WRITE | GUEST_EXEC)) | access;
                    if (new_perms == r->permissions) return 0;
                    int changed = (r->permissions & GUEST_EXEC) ? (new_perms & GUEST_WRITE) : (new_perms & GUEST_EXEC);
                    int need_inv = (protection & 4) != 0 ||
                                   (r->permissions & (GUEST_EXEC | GUEST_SHARED)) != 0 ||
                                   ((r->permissions & (GUEST_READ | GUEST_WRITE)) == GUEST_READ);
                    if (changed) kernel_darwin_set_platform_code(&current()->process, DARWIN_PLATFORM_CODE_UNKNOWN);
                    if (need_inv) exec_invalidate(current()->memory, start, size);
                    if (mprotect(guest_memory_data(current()->memory, start), (size_t)size,
                                 darwin_protection(protection)))
                        return -darwin_linux_errno(errno);
                    r->permissions = new_perms;
                    return 0;
                } else if (change == MEMORY_UNMAP) {
                    int need_inv = (r->permissions & (GUEST_EXEC | GUEST_SHARED)) != 0 ||
                                   ((r->permissions & (GUEST_READ | GUEST_WRITE)) == GUEST_READ);
                    if (need_inv) exec_invalidate(current()->memory, start, size);
                    if (munmap(guest_memory_data(current()->memory, start), (size_t)size))
                        return -darwin_linux_errno(errno);
                    KernelObjectId obj = r->object;
                    if (low + 1 < count)
                        memmove(&current()->memory->regions[low], &current()->memory->regions[low + 1],
                                (count - low - 1) * sizeof(*current()->memory->regions));
                    current()->memory->region_count = count - 1;
                    kernel_objects_unlisted(current()->memory, obj);
                    return 0;
                }
            }
        }
    }
    if (count >= SIZE_MAX / sizeof(GuestRegion) - 5) return -12;
    GuestRegion *updated = malloc((count + 5) * sizeof(*updated));
    if (!updated) return -12;
    size_t used = 0;
    int changed_code = 0;
    int need_exec_invalidate = (protection & 4) != 0 ||
                               (is_replace && mapping && (mapping->fd >= 0 || change == MEMORY_REPLACE_SHARED));
    int was_indexed = current()->memory->regions_indexed != 0 && !current()->memory->region_root;
    int inserted_replace = !is_replace;
    unsigned permissions = 0;
    if (is_replace) {
        permissions = guest_permissions(protection) | (mapping ? mapping->restrictions : 0) |
                      (!mapping || mapping->fd < 0 ? GUEST_ANONYMOUS : 0) |
                      (change == MEMORY_REPLACE_SHARED ? GUEST_SHARED : 0);
    }
    for (size_t index = 0; index < count; ++index) {
        GuestRegion region = *guest_region_at(current()->memory, index);
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) {
            if (!inserted_replace && was_indexed && low >= end) {
                updated[used++] = (GuestRegion){.start = {start}, .size = size, .permissions = permissions,
                                                .object = mapping ? mapping->object : (KernelObjectId){0},
                                                .offset = mapping ? mapping->offset : 0};
                inserted_replace = 1;
            }
            updated[used++] = region;
            continue;
        }
        if ((region.permissions & (GUEST_EXEC | GUEST_SHARED)) ||
            ((region.permissions & (GUEST_READ | GUEST_WRITE)) == GUEST_READ))
            need_exec_invalidate = 1;
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        if (low < from) updated[used++] = region_slice(region, low, from - low);
        if (change == MEMORY_PROTECT) {
            unsigned access = guest_permissions(protection);
            unsigned requested = access & (protection & 1 ? ~0u : ~(unsigned)GUEST_READ);
            unsigned forbidden = requested << GUEST_MAY_NOT_SHIFT;
            if (access & GUEST_WRITE) forbidden |= GUEST_SHARED_NO_WRITE;
            if (protection) forbidden |= GUEST_NO_ACCESS;
            if (protection & 4) forbidden |= GUEST_NO_EXEC;
            if (region.permissions & forbidden) {
                free(updated);
                return -LINUX_EACCES;
            }
            GuestRegion middle = region_slice(region, from, to - from);
            middle.permissions &= ~(GUEST_READ | GUEST_WRITE | GUEST_EXEC);
            middle.permissions |= guest_permissions(protection);
            if ((region.permissions & GUEST_EXEC) ? (middle.permissions & GUEST_WRITE) :
                                                    (middle.permissions & GUEST_EXEC)) changed_code = 1;
            updated[used++] = middle;
        }
        if (!inserted_replace && was_indexed && high >= end) {
            updated[used++] = (GuestRegion){.start = {start}, .size = size, .permissions = permissions,
                                            .object = mapping ? mapping->object : (KernelObjectId){0},
                                            .offset = mapping ? mapping->offset : 0};
            inserted_replace = 1;
        }
        if (high > to) updated[used++] = region_slice(region, to, high - to);
    }
    if (split_main_stack) {
        GuestRegion stack = current()->memory->stack;
        stack.permissions |= GUEST_ANONYMOUS;
        uint64_t low = stack.start.value, high = low + stack.size;
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        if (low < from) updated[used++] = region_slice(stack, low, from - low);
        if (high > to) updated[used++] = region_slice(stack, to, high - to);
    }
    if (!inserted_replace) {
        updated[used++] = (GuestRegion){.start = {start}, .size = size, .permissions = permissions,
                                        .object = mapping ? mapping->object : (KernelObjectId){0},
                                        .offset = mapping ? mapping->offset : 0};
    }
    void *address = guest_memory_data(current()->memory, start);
    if (changed_code) kernel_darwin_set_platform_code(&current()->process, DARWIN_PLATFORM_CODE_UNKNOWN);
    if (need_exec_invalidate) exec_invalidate(current()->memory, start, size);
    int result;
    if (is_replace) {
        int mflags = MAP_FIXED | (change == MEMORY_REPLACE_SHARED ? MAP_SHARED : MAP_PRIVATE) |
                     (mapping->fd < 0 ? MAP_ANON : 0);
        result = mmap(address, (size_t)size, darwin_protection(protection), mflags,
                                 mapping->fd, (off_t)mapping->offset) == MAP_FAILED ? -1 : 0;
    } else if (change == MEMORY_UNMAP)
        result = munmap(address, (size_t)size);
    else
        result = mprotect(address, (size_t)size, darwin_protection(protection));
    if (result) {
        int error = errno;
        free(updated);
        return -darwin_linux_errno(error);
    }
    GuestMemory old = *current()->memory;
    current()->memory->regions = updated;
    current()->memory->region_count = used;
    current()->memory->region_refs = NULL;
    current()->memory->region_root = NULL;
    current()->memory->region_gen = 0;
    if (was_indexed && !split_main_stack) {
        current()->memory->regions_indexed = 1;
    } else {
        darwin_regions_sort_and_index(current()->memory);
    }
    if (split_main_stack) current()->memory->stack = (GuestRegion){0};
    if (is_replace) kernel_object_mapping_added(current()->memory, mapping->object, permissions);
    for (size_t i = 0; change != MEMORY_PROTECT && i < count; ++i)
        if (guest_region_at(&old, i)->start.value < end &&
            guest_region_at(&old, i)->start.value + guest_region_at(&old, i)->size > start)
            kernel_objects_unlisted(current()->memory, guest_region_at(&old, i)->object);
    guest_regions_dispose(&old);
    return 0;
}

static int64_t mremap_guest(const uint64_t args[6]) {
    uint64_t old_addr = args[0], old_size = args[1], new_size = args[2], flags = args[3], new_addr = args[4];
    uint64_t a_old = 0, a_new = 0;
    unsigned perms = 0;
    int err = mm_validate_mremap(current()->memory, old_addr, old_size, new_size, flags, new_addr,
                                 &a_old, &a_new, &perms);
    if (err) return err;
    if (old_addr < current()->image_base + current()->image_size && current()->image_base < old_addr + a_old)
        return -LINUX_EINVAL;

    unsigned prot = mm_linux_prot_from_perms(perms);
    if (!can_protect(prot)) return -LINUX_EACCES;
    int fixed = (flags & LINUX_MREMAP_FIXED) != 0;

    if (!fixed && a_new == a_old) return (int64_t)old_addr;

    if (!fixed && a_new < a_old) {
        int64_t uerr = change_guest_memory(old_addr + a_new, a_old - a_new, 0, MEMORY_UNMAP, NULL);
        return uerr ? uerr : (int64_t)old_addr;
    }

    if (perms & GUEST_EXEC) kernel_darwin_set_platform_code(&current()->process, DARWIN_PLATFORM_CODE_UNKNOWN);
    if (!fixed && a_new > a_old) {
        uint64_t tail = old_addr + a_old;
        uint64_t grow = a_new - a_old;
        if (mm_range_free(current()->memory, tail, grow) &&
            current()->memory->region_count < SIZE_MAX / sizeof(GuestRegion) - 1) {
            void *ext = mmap((void *)(uintptr_t)tail, (size_t)grow, darwin_protection(prot),
                             MAP_ANON | MAP_PRIVATE, -1, 0);
            if (ext == (void *)(uintptr_t)tail) {
                GuestRegion *regions = guest_regions_reserve(current()->memory, current()->memory->region_count + 1);
                if (!regions) {
                    munmap(ext, (size_t)grow);
                    return -LINUX_ENOMEM;
                }
                current()->memory->regions = regions;
                darwin_regions_insert_sorted(current()->memory,
                    (GuestRegion){.start = {tail}, .size = grow, .permissions = guest_permissions(prot) | GUEST_ANONYMOUS});
                return (int64_t)old_addr;
            }
            if (ext != MAP_FAILED) munmap(ext, (size_t)grow);
        }
        if (!(flags & LINUX_MREMAP_MAYMOVE)) return -LINUX_ENOMEM;
    }

    uint64_t copy_len = a_old < a_new ? a_old : a_new;
    void *dest_ptr = MAP_FAILED;
    if (fixed) {
        if (new_addr < current()->image_base + current()->image_size && current()->image_base < new_addr + a_new)
            return -LINUX_EINVAL;
        if (current()->memory->stack.size &&
            new_addr < current()->memory->stack.start.value + current()->memory->stack.size &&
            new_addr + a_new > current()->memory->stack.start.value)
            return -LINUX_EINVAL;
        // Split/remove any overlapping regions at [new_addr, new_addr + a_new) and insert new region.
        size_t count = current()->memory->region_count;
        if (count >= SIZE_MAX / sizeof(GuestRegion) - 3) return -LINUX_ENOMEM;
        GuestRegion *updated = malloc((count + 3) * sizeof(*updated));
        if (!updated) return -LINUX_ENOMEM;
        size_t used = 0;
        uint64_t d_end = new_addr + a_new;
        for (size_t i = 0; i < count; ++i) {
            GuestRegion r = *guest_region_at(current()->memory, i);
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
        exec_invalidate(current()->memory, new_addr, a_new);
        dest_ptr = mmap((void *)(uintptr_t)new_addr, (size_t)a_new, PROT_READ | PROT_WRITE,
                                   MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0);
        if (dest_ptr == MAP_FAILED) {
            int e = errno;
            free(updated);
            return -darwin_linux_errno(e);
        }
        mm_copy_readable(current()->memory, dest_ptr, old_addr, copy_len);
        if (darwin_protection(prot) != (PROT_READ | PROT_WRITE))
            mprotect(dest_ptr, (size_t)a_new, darwin_protection(prot));
        updated[used++] = (GuestRegion){.start = {new_addr}, .size = a_new, .permissions = guest_permissions(prot) | GUEST_ANONYMOUS};
        guest_regions_dispose(current()->memory);
        current()->memory->regions = updated;
        current()->memory->region_count = used;
        darwin_regions_sort_and_index(current()->memory);
        change_guest_memory(old_addr, a_old, 0, MEMORY_UNMAP, NULL);
        return (int64_t)new_addr;
    }

    if (current()->memory->region_count >= SIZE_MAX / sizeof(GuestRegion) - 1) return -LINUX_ENOMEM;
    GuestRegion *regions = guest_regions_reserve(current()->memory, current()->memory->region_count + 1);
    if (!regions) return -LINUX_ENOMEM;
    current()->memory->regions = regions;
    dest_ptr = mmap(NULL, (size_t)a_new, PROT_READ | PROT_WRITE, MAP_ANON | MAP_PRIVATE, -1, 0);
    if (dest_ptr == MAP_FAILED) return -darwin_linux_errno(errno);
    mm_copy_readable(current()->memory, dest_ptr, old_addr, copy_len);
    if (darwin_protection(prot) != (PROT_READ | PROT_WRITE) &&
        mprotect(dest_ptr, (size_t)a_new, darwin_protection(prot))) {
        int e = errno;
        munmap(dest_ptr, (size_t)a_new);
        return -darwin_linux_errno(e);
    }
    darwin_regions_insert_sorted(current()->memory,
        (GuestRegion){.start = {(uintptr_t)dest_ptr}, .size = a_new, .permissions = guest_permissions(prot) | GUEST_ANONYMOUS});
    change_guest_memory(old_addr, a_old, 0, MEMORY_UNMAP, NULL);
    return (int64_t)(uintptr_t)dest_ptr;
}

static int64_t guest_madvise(uint64_t start, uint64_t size, uint64_t advice) {
    size_t mask = current()->memory->page_size - 1;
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
    if (guest_memory_piece_prefix(current()->memory, (GuestAddress){start}, size, GUEST_ANONYMOUS) != size)
        return -12;
    uint64_t end = start + size;
    for (size_t index = 0; index < current()->memory->region_count; ++index) {
        GuestRegion region = *guest_region_at(current()->memory, index);
        uint64_t low = region.start.value, high = low + region.size;
        if (low >= end || high <= start) continue;
        uint64_t from = low > start ? low : start;
        uint64_t to = high < end ? high : end;
        int protection = (region.permissions & (GUEST_READ | GUEST_EXEC) ? PROT_READ : 0) |
                         (region.permissions & GUEST_WRITE ? PROT_WRITE : 0);
        // The range is private anonymous memory owned by this worker. Replace
        // it with zero-fill pages while preserving its existing access rights.
        exec_invalidate(current()->memory, from, to - from);
        if (mmap(guest_memory_data(current()->memory, from), to - from, protection,
                 MAP_ANON | MAP_PRIVATE | MAP_FIXED, -1, 0) == MAP_FAILED)
            return -darwin_linux_errno(errno);
    }
    return 0;
}

static int64_t guest_mincore(uint64_t start, uint64_t length, uint64_t vec_addr) {
    size_t page = current()->memory->page_size;
    size_t mask = page - 1;
    if (start & mask) return -22;
    if (!length) return 0;
    if (length > SIZE_MAX - mask) return -12;
    size_t aligned = (length + mask) & ~mask;
    if (aligned > UINT64_MAX - start) return -12;
    size_t npages = aligned / page;
    if (guest_memory_piece_prefix(current()->memory, (GuestAddress){vec_addr}, npages, GUEST_WRITE) != npages)
        return -14;
    if (guest_memory_piece_prefix(current()->memory, (GuestAddress){start}, aligned, 0) != aligned)
        return -12;
    char *vec = guest_memory_data(current()->memory, vec_addr);
    if (mincore(guest_memory_data(current()->memory, start), aligned, vec) != 0)
        return -darwin_linux_errno(errno);
    for (size_t i = 0; i < npages; ++i)
        vec[i] = (char)(vec[i] & 1);
    return 0;
}

static int prepare_fork_poll_descriptions(GuestFdTable *files) {
    // A host fork copies the wrappers. Promote pipe and socket descriptions before copying
    // the wrappers so both processes use the identity that receives the child's hold.
    for (int fd = guest_fd_next(files, 0); fd >= 0; fd = guest_fd_next(files, fd + 1)) {
        GuestFileDescription *desc = guest_fd_acquire(files, fd);
        if (!desc) continue;
        const GuestFdResource *file = guest_file_resource(desc);
        int error = 0;
        if (file && (file->ops == &darwin_file_ops || guest_socket_resource(*file))) {
            KernelObjectId id;
            error = guest_socket_resource(*file) ? guest_socket_prepare_native_fork(*file)
                                                 : file->ops->poll_description(file->metadata, 1, &id);
        }
        guest_file_release(desc);
        if (error < 0) return error;
    }
    return 0;
}

// HostTask.fork (core/host.h): a host fork of this worker as guest process args[5], whose
// record core made with the child's credentials and namespaces (kernel_clone_task); the result is
// the child's host pid, which core records as its host. The parent prepares what the child
// inherits, registers it with the supervisor, which watches its end, and only then lets it go on:
// the child waits for that before it takes the pid (kernel_process_forked).
static int64_t fork_host(KernelTask *caller, const uint64_t args[6]) {
    // A host that creates no process runs every guest process in this one (darwin_guest_set_inprocess),
    // and never comes here; without that, it has no fork to give.
    if (!darwin_host_abilities()->create_processes) return -LINUX_ENOSYS;
    uint64_t flags = args[0];
    int32_t pid = (int32_t)args[5];
    KernelProcessTable *table = &shared_instance.processes;
    KernelPidRecord record;
    int64_t result = kernel_ptable_get(table, pid, &record);
    if (!result) result = prepare_fork_poll_descriptions(kernel_task_files(kernel_current)->table);
    if (result) return result;
    int ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ready)) return -darwin_linux_errno(errno);
    // Promotion changes process-local wrappers. Both sides must inherit the
    // same description before the host makes a copy of the descriptor table.
    result = kernel_files_fork_prepare(&current()->kernel_files, pid, 0);
    if (result) {
        close(ready[0]);
        close(ready[1]);
        return result;
    }
    sigset_t previous;
    pid_t child = fork_host_child(&previous);
    if (!child) {
        atomic_store(&has_spawned_children, 0);
        close(ready[1]);
        char byte;
        ssize_t received;
        do { received = read(ready[0], &byte, sizeof(byte)); } while (received < 0 && errno == EINTR);
        close(ready[0]);
        if (received != sizeof(byte)) _exit(125);
        // The process's locks, which other threads of the parent may have held, are new; the ones
        // this call holds (ALL) are taken again.
        kernel_locks_after_fork(caller);
        table->lock_host = getpid();
        kernel_local_instance_forked(&shared_instance);
        kernel_process_forked(caller, pid, getpid(), 0);
        kernel_epoll_forked(host_events_registry());
        kernel_files_after_fork(&current()->kernel_files, 1);
        darwin_futex_reset_after_fork(&current()->futexes);
        mm_forked(current()->memory);
        signals_after_fork(pid, 0, flags);
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
        return 0;
    }
    int error = errno;
    close(ready[0]);
    result = child < 0 ? -darwin_linux_errno(error) : 0;
    int objects = 0;
    if (!result) objects = !(result = kernel_objects_fork(current()->memory, pid, 0));
    if (!result) result = kernel_ptable_set_host(table, pid, child, 0);
    if (!result) result = watch_host_child(child, pid, record.identity);
    if (!result)
        result = job_call((JobRequest){.operation = JOB_FORK, .target = child, .argument = pid,
                                       .exit_identity = record.identity,
                                       .fork_options = flags & KERNEL_CLONE_PARENT ? JOB_FORK_INHERIT_PARENT : 0},
                          -1, NULL);
    if (!result) {
        atomic_store(&has_spawned_children, 1);
        char byte = 0;
        ssize_t written;
        do { written = send(ready[1], &byte, sizeof(byte), MSG_NOSIGNAL); } while (written < 0 && errno == EINTR);
        if (written != sizeof(byte)) result = -darwin_linux_errno(errno);
    }
    close(ready[1]);
    if (child < 0) kernel_files_fork_prepare(&current()->kernel_files, pid, 1);
    if (child > 0 && result < 0) {
        // The child ends without running: closing `ready` ends its wait (_exit(125)).
        forget_host_pid(child);
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        if (objects) kernel_objects_fork(current()->memory, pid, 1);
        kernel_files_fork_prepare(&current()->kernel_files, pid, 1);
    }
    return result < 0 ? result : child;
}

#if defined(__aarch64__)
int64_t darwin_guest_spawn(KernelTask *caller, const DarwinSpawnRequest *request) {
    if (inprocess) return -LINUX_EOPNOTSUPP;
    if (request->set_exec) {
        if (!fixed_native_exec_ready() || kernel_vfork_active(caller->process)) return -LINUX_EOPNOTSUPP;
        int64_t r = exec_guest(caller, request->exec, request);
        kernel_lock_release(caller);
        return r;
    }
    int outcome[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, outcome)) return -darwin_linux_errno(errno);
    fcntl(outcome[0], F_SETFD, FD_CLOEXEC);
    fcntl(outcome[1], F_SETFD, FD_CLOEXEC);
    kernel_lock_acquire(caller, KSYS_LOCK_ALL);
    int64_t pid = kernel_clone_guest(caller, (KernelCloneArgs){.flags = 17}, KERNEL_TASK_PROCESS);
    if (!pid) {
        kernel_lock_release(caller);
        close(outcome[0]);
        fixed_native_fork_child(0);
        int error = kernel_darwin_spawn_apply(caller, request);
        if (!error) error = (int)exec_guest(caller, request->exec, NULL);
        kernel_lock_release(caller);
        ssize_t written;
        do { written = send(outcome[1], &error, sizeof(error), MSG_NOSIGNAL); }
        while (written < 0 && errno == EINTR);
        close(outcome[1]);
        if (error || written != sizeof(error)) _exit(126);
        return 0;
    }
    kernel_lock_release(caller);
    close(outcome[1]);
    int error;
    ssize_t received = 0;
    if (pid > 0) {
        do { received = recv(outcome[0], &error, sizeof(error), MSG_WAITALL); }
        while (received < 0 && errno == EINTR);
    }
    close(outcome[0]);
    if (pid < 0) return pid;
    if (received == sizeof(error) && !error) return pid;
    const uint64_t wait_args[6] = {(uint64_t)pid, 0, 0, 0, 0, 0};
    kernel_wait4(caller, wait_args);
    kernel_lock_release(caller);
    return received == sizeof(error) ? error : -LINUX_EIO;
}
#endif

static void release_inline_copy(void *saved, KernelVforkChild *child) {
    (void)saved;
    guest_fd_table_after_fork(&child->files);
    if (kernel_vfork_release(child)) free(child);
}

static void become_inline_exec_worker(KernelTask *caller, int32_t guest) {
    kernel_locks_after_fork(caller); // the parent's, which the vfork child shares (and holds ALL of)
    shared_instance.processes.self = guest;
    shared_instance.processes.lock_host = getpid();
    kernel_local_instance_forked(&shared_instance);
    kernel_epoll_forked(host_events_registry());
    guest_fd_table_after_fork(&root.files);

    for (DarwinGuestThread *thread = root.threads; thread; thread = thread->next) {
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
    guest_fd_table_restore(&root.files, &child->files);
    kernel_files_move(&root.kernel_files, &child->kernel_files, &root.files);
    kernel_seccomp_after_fork(&root.process, caller);
    kernel_vfork_become(caller, &root.process, release_inline_copy);

    kernel_files_after_fork(&root.kernel_files, 1);
    darwin_futex_reset_after_fork(&root.futexes);
    signals_after_fork(guest, 1, 0);
    task.engine->forked();
}

// The guest has resolved execve in its old image. A native child waits behind
// a gate while the parent binds the existing guest PID to its host PID.
static int64_t fork_inline_exec(KernelTask *caller, KernelFiles *files, int *installed) {
    if (!darwin_host_abilities()->create_processes) return -LINUX_ENOSYS; // as darwin_guest_fork
    int32_t guest = caller->process->pid;
    int error = prepare_fork_poll_descriptions(files->table);
    if (error) return error;
    int ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ready)) return -darwin_linux_errno(errno);
    error = kernel_files_fork_prepare(files, guest, 0);
    int files_prepared = !error;
    if (!error) error = kernel_objects_fork(current()->memory, guest, 0);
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
            forget_host_pid(host);
            while (waitpid(host, NULL, 0) < 0 && errno == EINTR) {}
        }
        if (memory_prepared) kernel_objects_fork(current()->memory, guest, 1);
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
        kernel_block_begin_current();
        while (read(ready[0], &byte, sizeof(byte)) < 0 && errno == EINTR) {}
        kernel_block_end_current();
    }
    close(ready[0]);
    return host;
}

void darwin_guest_terminal_signal(int signal) { kernel_signal_from_terminal(&root.process, 0, signal); }

static void darwin_guest_on_exit_locked(int status, int signal_lock_held) {
    if (__atomic_exchange_n(&root.exit_ran, 1, __ATOMIC_ACQ_REL)) return;
    if (!signal_lock_held) record_worker_end(REC_HOST_GUEST_END, 0, status);
    // Mark all sibling threads exiting before tearing down Mach ports, so any thread woken
    // from mach_msg_receive with MACH_RECEIVE_PORT_DIED exits cleanly instead of returning
    // to userspace and trapping (e.g. CFRunLoop BRK turning clean exit(0) into SIGTRAP).
    for (KernelTask *task = root.process.tasks; task; task = task->next_task)
        __atomic_store_n(&task->exiting, 1, __ATOMIC_RELEASE);
    // Stop new doorbell callbacks. An in-flight Mach poll still owns the ABI lock.
    kernel_wake_set_receiver(&shared_instance.wake, NULL, NULL);
    kernel_wake_service_arm(&shared_instance.wake, 0);
    stop_relay(&root);
#if defined(__aarch64__)
    const DarwinHost *mach = darwin_guest_mach_host();
    if (mach && darwin_host_abilities()->owns_process)
        kernel_darwin_worker_exit(&root.process, mach);
    else if (mach)
        kernel_darwin_reset(&root.process.darwin, mach, 0);
#endif
    int held_signal = signal_lock_held ||
                      (kernel_current && kernel_current->process == &root.process &&
                       (kernel_current->locks_held & KERNEL_HELD_SIGNALS));
    if (held_signal) {
        __atomic_store_n(&root.process.host, NULL, __ATOMIC_RELEASE);
    } else {
        KernelTask sync = {.process = &root.process};
        kernel_lock_acquire(&sync, KSYS_LOCK_SIGNAL);
        root.process.host = NULL;
        kernel_lock_release(&sync);
    }
    kernel_builtin_exit(&mounts.vfs);
    kernel_tmpfs_rights_exit(root.process.instance);
    posix_pty_bridge_flush();
    // A forked process's end is the supervisor's to attest, and its parent's worker imports it
    // (darwin_instance_shared_import): it leaves its CPU times. The first process, which the
    // supervisor started, reports its own.
    KernelPidRecord self;
    if (!kernel_ptable_get(&shared_instance.processes, root.process.pid, &self) && self.parent) {
        struct rusage own;
        if (!getrusage(RUSAGE_SELF, &own))
            kernel_ptable_exit_usage(&shared_instance.processes, root.process.pid, usage_ns(own.ru_utime),
                                     usage_ns(own.ru_stime));
        return;
    }
    darwin_instance_shared_exited(&shared_instance, getpid(), (status & 255) << 8);
}

void darwin_guest_on_exit(int status) { darwin_guest_on_exit_locked(status, 0); }

static int64_t guest_msync(uint64_t start, uint64_t length, uint64_t flags) {
    // Linux: MS_ASYNC=1, MS_INVALIDATE=2, MS_SYNC=4
    if ((flags & ~UINT64_C(7)) || (flags & 5u) == 5u) return -LINUX_EINVAL;
    size_t mask = current()->memory->page_size - 1;
    if (start & mask) return -LINUX_EINVAL;
    if (!length) return 0;
    if (length > SIZE_MAX - mask) return -LINUX_ENOMEM;
    size_t aligned = (length + mask) & ~mask;
    if (aligned > UINT64_MAX - start) return -LINUX_ENOMEM;
    if (guest_memory_piece_prefix(current()->memory, (GuestAddress){start}, aligned, 0) != aligned)
        return -LINUX_ENOMEM;
    int dflags = ((flags & 1u) ? MS_ASYNC : 0) |
                 ((flags & 2u) ? MS_INVALIDATE : 0) |
                 ((flags & 4u) ? MS_SYNC : 0);
    if (!dflags) return 0;
    return msync(guest_memory_data(current()->memory, start), aligned, dflags) ? -darwin_linux_errno(errno) : 0;
}

// KernelHostUsage: the host's own; a thread's is the process's (Darwin keeps none per thread here);
// the children's, in an instance, what core counted of them as well as the host's.
int darwin_guest_usage(KernelTask *caller, int who, KernelRusage *out) {
    int dwho = who == KERNEL_RUSAGE_CHILDREN ? RUSAGE_CHILDREN : RUSAGE_SELF;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    if (getrusage(dwho, &ru) < 0) return -darwin_linux_errno(errno);
    if (dwho == RUSAGE_CHILDREN) {
        // The children the process waited for, as the table counts them.
        KernelPidRecord self;
        if (!kernel_ptable_get(&shared_instance.processes, caller->process->pid, &self)) {
            ru.ru_utime = usage_time(self.children_user_ns);
            ru.ru_stime = usage_time(self.children_system_ns);
        }
    }
    host_rusage_to_kernel(&ru, out);
    return 0;
}

// futex, its waiters known by tid, so that a signal for one interrupts its wait (darwin_guest_kick).
int64_t darwin_guest_futex(KernelTask *caller, const uint64_t args[6]) {
    DarwinGuestThread *thread = darwin_guest_thread_current();
    uint32_t command = (uint32_t)args[1] & ~(uint32_t)(KERNEL_FUTEX_PRIVATE_FLAG | KERNEL_FUTEX_CLOCK_REALTIME);
    if ((command == KERNEL_FUTEX_WAIT || command == KERNEL_FUTEX_WAIT_BITSET) && kernel_signal_deliverable(caller))
        return -LINUX_EINTR;
    return darwin_futex_tid(&current()->futexes, current()->memory, args, thread ? (uint32_t)thread->tid : 0);
}

// ---- The worker's part of its processes' Host (core/host.h) --------------------------------------
//
// Memory in window_memory.h's space is core/mm's (memory_managed), on the host's pieces of each range;
// a program in the host's own memory (at fixed addresses) is the engine's. A vfork child that runs on
// one of the process's threads (fixed_native.c, start_inline_vfork) shares the memory; what is the
// process's alone (its descriptors outside core, its limits, a fork of it) it does not have: ENOSYS.

static int64_t mem_map(KernelTask *task, const uint64_t args[6]) {
    // MM_FILE permits a concurrent close. Keep this open description through
    // the entire map, including callbacks, even if the fd number is reused.
    GuestFileDescription *file = NULL;
    if (!(args[3] & LINUX_MAP_ANONYMOUS)) {
        file = guest_fd_acquire(kernel_task_files(task)->table, (int)(uint32_t)args[4]);
        if (!file) return -LINUX_EBADF;
    }
    int64_t result = memory_managed() ? map_managed_guest(file, args) : map_guest(file, args);
    if (file) guest_file_release(file);
    return result;
}

static int64_t mem_unmap(KernelTask *task, uint64_t address, uint64_t size) {
    (void)task;
    if (!memory_managed()) return change_guest_memory(address, size, 0, MEMORY_UNMAP, NULL);
    MmSpace space = memory_space();
    return mm_unmap(&space, address, size);
}

static int64_t mem_protect(KernelTask *task, uint64_t address, uint64_t size, uint64_t prot) {
    (void)task;
    if (!memory_managed()) return change_guest_memory(address, size, prot, MEMORY_PROTECT, NULL);
    MmSpace space = memory_space();
    return mm_protect(&space, address, size, prot);
}

static int64_t mem_remap(KernelTask *task, const uint64_t args[6]) {
    (void)task;
    if (!memory_managed()) return mremap_guest(args);
    MmSpace space = memory_space();
    return mm_remap(&space, args);
}

static int64_t mem_advise(KernelTask *task, uint64_t address, uint64_t size, uint64_t advice) {
    (void)task;
    if (!memory_managed()) return guest_madvise(address, size, advice);
    MmSpace space = memory_space();
    return mm_advise(&space, address, size, advice);
}

static int64_t mem_mincore(KernelTask *task, uint64_t address, uint64_t size, uint64_t vector) {
    (void)task;
    if (!memory_managed()) return guest_mincore(address, size, vector);
    MmSpace space = memory_space();
    return mm_mincore(&space, address, size, vector);
}

static int64_t mem_sync(KernelTask *task, uint64_t address, uint64_t size, uint64_t flags) {
    (void)task;
    if (!memory_managed()) return guest_msync(address, size, flags);
    MmSpace space = memory_space();
    return mm_sync(&space, address, size, flags);
}

// core/mm's heap, from the end of the program's image, in the memory it keeps; a program in the
// host's own memory (at fixed addresses, window_memory.h) has a heap that does not move.
static uint64_t mem_brk(KernelTask *task, uint64_t address) {
    (void)task;
    DarwinGuestProcess *self = current();
    if (!memory_managed()) return self->brk;
    MmSpace space = memory_space();
    return mm_brk(&space, self->image_base + self->image_size, &self->brk, address);
}

int64_t darwin_guest_memfd_create(KernelTask *task, uint64_t name, uint64_t flags) {
    if (kernel_vfork_active(task->process)) return -LINUX_ENOSYS;
    return memfd_create_host(name, flags);
}

// fork: a copy of the process; core runs a vfork as one here (HostTask.clone_fs_vfork is 0).
int64_t darwin_guest_fork(KernelTask *task, const uint64_t args[6]) {
    int gate_err = posix_snapshot_freeze_gate(task);
    if (gate_err) return gate_err;
    if (kernel_vfork_active(task->process)) return -LINUX_ENOSYS;
    const uint64_t fork_flags = KERNEL_CLONE_FILES | KERNEL_CLONE_FS |
                                KERNEL_CLONE_PARENT_SETTID | KERNEL_CLONE_CHILD_SETTID |
                                KERNEL_CLONE_CHILD_CLEARTID | KERNEL_CLONE_NEWUSER | KERNEL_CLONE_NEWPID |
                                KERNEL_CSIGNAL | KERNEL_CLONE_PARENT | KERNEL_CLONE_CLEAR_SIGHAND;
    if (args[0] & ~fork_flags) return -LINUX_EINVAL;
    uint64_t align_mask = task->process->machine == GUEST_AARCH64 ? 15 : 7;
    if (args[1] && ((args[1] & align_mask) || args[1] < 16 ||
        guest_memory_prefix(current()->memory, (GuestAddress){args[1] - 16}, 16, GUEST_WRITE) != 16))
        return -LINUX_EFAULT;
    // The child in this host process (refactor/22-single-process.md, section 15), the pid core made
    // for it in args[5].
    if (inprocess) {
        KernelCloneArgs request = {.flags = args[0], .stack = args[1], .parent_tid = args[2],
                                   .child_tid = args[3], .tls = args[4]};
        return kernel_inprocess_fork(inprocess, task, &request, (int32_t)args[5]);
    }
    return fork_host(task, args);
}

// prlimit64 of the calling process: its limits, which its threads change beside each other
// (prlimit's class holds the address space alone): limits_lock, around the table only.
int64_t darwin_guest_prlimit(KernelTask *task, const uint64_t args[6]) {
    if (kernel_vfork_active(task->process)) return -LINUX_ENOSYS; // core's answer, Linux's defaults
    int32_t pid = (int32_t)args[0];
    uint32_t res = (uint32_t)args[1];
    if (pid && pid != task->process->pid) return -LINUX_EPERM;
    if (res >= 16) return -LINUX_EINVAL;
    DarwinGuestProcess *self = current();
    uint64_t lim[2], old[2];
    if (args[2] && copy_guest_value(args[2], lim, sizeof(lim), 0)) return -LINUX_EFAULT;
    if (args[2] && lim[0] > lim[1]) return -LINUX_EINVAL;
    int capable = kernel_cred_capable(kernel_cred_current(), KERNEL_CAP_SYS_RESOURCE);
    int error = 0;
    pthread_mutex_lock(&limits_lock);
    memcpy(old, self->rlimits[res], sizeof(old));
    if (args[2] && lim[1] > old[1] && !capable) error = -LINUX_EPERM;
    else if (args[2]) memcpy(self->rlimits[res], lim, sizeof(lim));
    pthread_mutex_unlock(&limits_lock);
    if (error) return error;
    if (args[3] && copy_guest_value(args[3], old, sizeof(old), 1)) return -LINUX_EFAULT;
    if (args[2] && res == 7) { // RLIMIT_NOFILE
        int cap = lim[0] >= GUEST_FD_LIMIT ? GUEST_FD_LIMIT : (int)lim[0];
        guest_fd_set_limit(self->kernel_files.table, cap);
    }
    return 0;
}

static int64_t task_futex(KernelTask *task, const uint64_t args[6]) {
    if (kernel_vfork_active(task->process)) return -LINUX_ENOSYS;
    return darwin_guest_futex(task, args);
}

// HostMem.map_file: shmat's mapping of a System V segment's file, a tmpfs file of the instance
// (core/ipc/sysvipc.h), which is mapped as a memfd is.
int64_t darwin_guest_map_file(KernelTask *caller, const GuestFdResource *file, const uint64_t args[6]) {
    (void)caller;
    if (!kernel_tmpfs_is_memfd(file) && !kernel_tmpfs_is_darwin_shm(file)) return -LINUX_ENODEV;
    if (!memory_managed()) return kernel_tmpfs_object_map(file, args, map_guest_backing, NULL);
    MmSpace space = memory_space();
    return kernel_tmpfs_object_map(file, args, managed_map, &space);
}

const HostMem darwin_guest_mem = {
    .map = mem_map, .unmap = mem_unmap, .protect = mem_protect, .remap = mem_remap, .advise = mem_advise,
    .mincore = mem_mincore, .sync = mem_sync, .brk = mem_brk, .map_file = darwin_guest_map_file,
    .memfd_create = darwin_guest_memfd_create,
};
const HostTask darwin_guest_task = {
    .fork = darwin_guest_fork, .execve = darwin_guest_execve, .futex = task_futex, .prlimit = darwin_guest_prlimit,
    .usage = darwin_guest_usage,
};

// ---- Guest processes in this host process (refactor/22-single-process.md, section 15) ------------
//
// The machinery is core's (core/task/inprocess.h); the worker fills KernelInprocessOps from these and
// its engine's. A process here is what darwin_guest_init makes of the root, for another guest process:
// its KernelProcess (core fills its state, kernel_process_fork_state), its descriptors and file state
// over the same file systems, its sockets over them, its signals' relay. Its memory and
// its threads are the engine's. Each has core's locks of its own; they share the
// engine and its lock, which no system call holds while core runs it.

void darwin_guest_set_inprocess(KernelInprocess *set) {
    inprocess = set;
    // Each process takes what the table queued for it, and the host's signals are caught whatever
    // the root does with them (route_signal).
    kernel_wake_set_receiver(&shared_instance.wake, kernel_process_set_relay, &set->set);
    kernel_signal_route_all(&root.process);
}

int darwin_guest_process_new(const KernelProcess *creator, GuestMemory *memory, DarwinGuestSpace *space,
                             KernelProcess **out, GuestFdTable **files, KernelFiles **kernel_files) {
    const KernelProcess *model = &owner_of(creator)->process;
    DarwinGuestProcess *self = calloc(1, sizeof(*self));
    if (!self) return -LINUX_ENOMEM;
    // Field by field into calloc's zeros, never as a value: KernelProcess is over a megabyte
    // (core/task/task.h), more than a stack it may be built on holds.
    self->process.machine = model->machine;
    self->process.abi = model->abi;
    self->process.host = &host_system;
    self->process.memory = memory;
    self->process.instance = model->instance;
    self->process.files = &self->kernel_files;
    self->process.sockets = &self->sockets;
    kernel_locks_init(&self->process.locks);
    memory->objects = model->instance->objects;
    self->memory = memory;
    self->space = space;
    darwin_futex_share(&self->futexes, model->instance->futexes);
    // Its limits are the creator's, as a fork's and an execve's are.
    memcpy(self->rlimits, owner_of(creator)->rlimits, sizeof(self->rlimits));
    self->sockets = root.sockets;
    self->sockets.memory = memory;
    self->sockets.files = &self->files;
    self->sockets.kernel_files = &self->kernel_files;
    if (start_relay(self)) {
        free(self);
        return -LINUX_EAGAIN;
    }
    pthread_mutex_lock(&threads_lock);
    self->next = root.next;
    root.next = self;
    pthread_mutex_unlock(&threads_lock);
    *out = &self->process;
    *files = &self->files;
    *kernel_files = &self->kernel_files;
    return 0;
}

void darwin_guest_process_forked(KernelProcess *child, const KernelProcess *parent) {
    DarwinGuestProcess *self = owner_of(child), *from = owner_of(parent);
    self->sockets.files = self->kernel_files.table;
    self->brk = from->brk;
    self->image_base = from->image_base;
    self->image_size = from->image_size;
}

KernelFutexTable *darwin_guest_futex_table(KernelProcess *process) {
    return &owner_of(process)->futexes;
}

void darwin_guest_process_free(KernelProcess *process) {
    DarwinGuestProcess *self = owner_of(process);
    if (self == &root) return;
    stop_relay(self);
    pthread_mutex_lock(&threads_lock);
    for (DarwinGuestProcess **link = &root.next; *link; link = &(*link)->next)
        if (*link == self) {
            *link = self->next;
            break;
        }
    while (relaying) { // a pass may be on it; its `next` stays as it was
        pthread_mutex_unlock(&threads_lock);
        sched_yield();
        pthread_mutex_lock(&threads_lock);
    }
    pthread_mutex_unlock(&threads_lock);
    // A signalfd another process inherited may still name the process (core/task/signalfd.h).
    if (!self->process.signalfds) free(self);
}


