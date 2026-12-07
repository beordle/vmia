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
#include "fixed_native.h"
#include "guest_futex.h"
#include "guest_services.h"
#include "instance_jobs.h"
#include "instance_shared.h"
#include "proxy_fs.h"
#include "shared_cache.h"
#include "unix_message.h"
#include "../posix/host_events.h"
#include "../../abi/guest_abi.h"
#include "abi/darwin/macho.h"
#include "abi/darwin/sandbox.h"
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

typedef struct DarwinWaitChild {
    struct DarwinWaitChild *next;
    pid_t pid, pgid;
    int32_t owner;
    uint64_t exit_watch;
    uint64_t core_identity;
    int exited, exit_status, core_wait;
} DarwinWaitChild;

// XNU allocates native PIDs below 100000. Remember which native SIGCHLDs
// belong to core-owned waits, including ones already consumed by the guest.
enum { DARWIN_NATIVE_PID_LIMIT = 100000 };
static _Atomic uint64_t native_core_wait[(DARWIN_NATIVE_PID_LIMIT + 63) / 64];

// What the macOS worker still keeps for the process itself; moves into `process` as its system
// calls move into core/ (refactor/02-context.md, 2.2).
static struct {
    GuestMemory *memory;
    GuestFdTable files;
    KernelFiles kernel_files;
    ProxyFs mounts[ROOTFS_MOUNT_COUNT];
    KernelOverlayFs root_overlay;
    DarwinBootCode boot_code;
    KernelMount devices; // the lower layer of the kernel's /dev (darwin_devices_ops)
    int broker;
    int in_instance;
    int trace_fd;
    uint64_t brk;
    uint64_t image_base;
    size_t image_size;
    DarwinGuestExec exec;
    pthread_mutex_t *lock;
    DarwinWaitChild *wait_children; // direct native children whose host wait status is still available
    unsigned core_wait_children;
    uint64_t reaped_for_core_user_ns, reaped_for_core_system_ns;
    int child_events;
    int may_auto_reap_children;
    uint64_t rlimits[16][2];
    pid_t initial_pid;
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
    if (!instance) {
        fputs("elfrun: egress configuration requires an instance\n", stderr);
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

static int64_t darwin_vfs_pid(void) { return darwin_checkpoint_memory_active() ? process.pid : getpid(); }
static int64_t darwin_vfs_ppid(void) {
    return getpid() == task.initial_pid ? 1 : (int64_t)getppid();
}

void darwin_guest_unlock_for_wait(void) {
    exec_host_block();
    pthread_mutex_unlock(task.lock);
}
void darwin_guest_lock_after_wait(void) {
    pthread_mutex_lock(task.lock);
    exec_host_unblock();
}
static void darwin_block_unlock(void *ctx) {
    (void)ctx;
    darwin_guest_unlock_for_wait();
}
static void darwin_block_lock(void *ctx) {
    (void)ctx;
    darwin_guest_lock_after_wait();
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

int32_t darwin_guest_thread_id(const KernelTask *thread, int32_t candidate) {
    if (!process.host_user_namespaces) return candidate;
    KernelProcessTable *table = kernel_cred_table(&process);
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
    int32_t owner = process.pid;
    for (DarwinGuestThread *live = threads; live; live = live->next)
        if (!live->task.exiting) owner = live->tid;
    for (DarwinWaitChild *child = task.wait_children; child; child = child->next)
        if (child->owner == thread->tid) child->owner = owner;
    kernel_task_unlink(&thread->task);
    kernel_seccomp_clear(&thread->task);
    if (process.host_user_namespaces)
        kernel_ptable_remove_thread(kernel_cred_table(&process), thread->tid);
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
        int32_t guest = kernel_ptable_pid_of_host(kernel_cred_table(&process), info->si_pid);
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
    if (host == SIGCHLD && info->si_code > 0 && info->si_code < SI_USER &&
        (unsigned)info->si_pid < DARWIN_NATIVE_PID_LIMIT &&
        (atomic_load_explicit(&native_core_wait[info->si_pid / 64], memory_order_relaxed) &
         (UINT64_C(1) << (info->si_pid % 64)))) return;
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

// The thread a child's signal `signo` falls back to (kernel_signal_post_child): one that blocks it,
// else the running one. Under threads_lock.
static KernelTask *child_signal_recipient(uint32_t signo) {
    uint64_t bit = UINT64_C(1) << (signo - 1);
    for (DarwinGuestThread *thread = threads; thread; thread = thread->next)
        if (kernel_vfork_thread_mask(&thread->task, &process) & bit) return &thread->task;
    return current_thread ? &current_thread->task : NULL;
}

static void post_child_signal(const LinuxSignalfdSiginfo *info) {
    if (!info->ssi_signo || info->ssi_signo > 64) return;
    pthread_mutex_lock(&threads_lock);
    kernel_signal_post_child(&process, child_signal_recipient(info->ssi_signo), info);
    pthread_mutex_unlock(&threads_lock);
}

void darwin_guest_child_notice(void *context, const KernelPidNotice *notice) {
    (void)context;
    if (notice->pid != process.pid || notice->host != getpid()) return;
    if (notice->signal && notice->core_wait && !notice->mailbox) post_child_signal(&notice->info);
    // Wake mixed waits even when the guest ignores the signal.
    atomic_fetch_add_explicit(&process.signal_events, 1, memory_order_release);
    signal_posted(&process);
}

// Serialize with the guest parent's exit. Once the parent leaves, the
// reaper chosen by the process table can import the same observation.
int darwin_guest_import_child_exit(int32_t pid, int64_t host, uint64_t identity, int status,
                                    uint64_t user_ns, uint64_t system_ns) {
    pthread_mutex_lock(task.lock);
    KernelPidRecord child;
    int retry = 0;
    if (!kernel_ptable_get(&shared_instance.processes, pid, &child) &&
        child.identity == identity && child.host == host && !(child.flags & KERNEL_PID_HOST_GONE)) {
        if (child.parent && child.parent != process.pid) retry = 1;
        else kernel_instance_process_gone(&shared_instance.instance, host, status, user_ns, system_ns);
    }
    pthread_mutex_unlock(task.lock);
    return retry;
}

static void route_signal(int signal, HostSignalRoute route) {
    int host = darwin_linux_to_darwin_sig(signal);
    if (!host || (engine_signals() & 1u << (host - 1))) return;
    // No SA_RESTART: a host call the signal interrupts fails with EINTR, and the kernel decides
    // whether the guest's call does too. The worker's kicks come as SIGURG: it stays caught.
    struct sigaction action = {.sa_sigaction = catch_signal, .sa_flags = SA_SIGINFO | SA_ONSTACK};
    sigfillset(&action.sa_mask);
    if (route == HOST_SIGNAL_IGNORE && host != SIGURG) {
        action = (struct sigaction){.sa_handler = SIG_IGN};
    }
    if (host == SIGCHLD) {
        const LinuxSigAction *guest = kernel_signal_action(&process, signal);
        if (guest->handler == KERNEL_SIG_IGN || (guest->flags & LINUX_SA_NOCLDWAIT)) {
            action.sa_flags |= SA_NOCLDWAIT;
            task.may_auto_reap_children = 1;
        }
    }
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

static int64_t send_signal_canonical(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                                     const LinuxSignalfdSiginfo *info, const KernelSignalTarget *resolved) {
    KernelProcessTable *table = kernel_cred_table(sender->process);
    if (kind != HOST_SIGNAL_THREAD && target > 0 &&
        !kernel_ptable_init_signal_allowed(table, sender->process->pid, target, (int)info->ssi_signo)) return 0;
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
    if (resolved) {
        if (resolved->vfork || !resolved->host) {
            for (DarwinGuestThread *thread = threads; thread; thread = thread->next)
                if (thread->task.process->pid == target)
                    return info->ssi_signo ? kernel_signal_post(thread->task.process, &thread->task, kind, info) : 0;
            return -LINUX_ESRCH;
        }
        return host_kill((int32_t)resolved->host, (int)info->ssi_signo);
    }
    const KernelCredentials *cred = kernel_task_cred(sender);
    if (cred->user_namespace) {
        KernelPidRecord member;
        if (target <= 0 || !table || kernel_ptable_get(table, target, &member) || member.kind != KERNEL_PID_PROCESS)
            return -LINUX_ESRCH;
        int permission = kernel_cred_may_signal(cred, member.cred.uid, member.cred.suid, (int)info->ssi_signo, 0);
        if (permission) return permission;
    }
    KernelPidRecord member;
    if (target > 0 && table && !kernel_ptable_get(table, target, &member)) {
        if (!member.host) {
            for (DarwinGuestThread *thread = threads; thread; thread = thread->next)
                if (thread->task.process->pid == target)
                    return info->ssi_signo ? kernel_signal_post(thread->task.process, &thread->task, kind, info) : 0;
            return -LINUX_ESRCH;
        }
        target = (int32_t)member.host;
    }
    return host_kill(target, (int)info->ssi_signo);
}

static int64_t send_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info) {
    return send_signal_canonical(sender, kind, target, group, info, NULL);
}

static int64_t send_guest_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                                 const LinuxSignalfdSiginfo *info) {
    const KernelProcess *calling = sender->process;
    int32_t pid = calling->pid;
    KernelProcessTable *table = kernel_cred_table(calling);
    if (!table || (!table->records->darwin_sandbox_schema && !kernel_ptable_pidns_id(table, pid)))
        return send_signal(sender, kind, target, group, info);
    KernelPidRecord caller;
    int32_t session = kernel_ptable_get(table, pid, &caller) ? 0 : caller.sid;
    if (kind == HOST_SIGNAL_THREAD) {
        if (group > 0 && !(group = kernel_ptable_pid_resolve(table, pid, group))) return -LINUX_ESRCH;
        target = kernel_ptable_pid_resolve(table, pid, target);
        KernelSignalTarget thread;
        if (!target || kernel_ptable_thread_target(table, group, target, &thread)) return -LINUX_ESRCH;
        int error = kernel_process_may_signal(sender, table, session, &thread, (int)info->ssi_signo);
        if (error || thread.zombie) return error;
        if (!kernel_ptable_init_signal_allowed(table, pid, thread.tgid, (int)info->ssi_signo)) return 0;
        return send_signal_canonical(sender, kind, target, thread.tgid, info, &thread);
    }
    KernelSignalTarget one, *targets = &one;
    int capacity = 1;
    if (target <= 0) {
        targets = malloc(KERNEL_PID_SLOTS * sizeof(*targets));
        if (!targets) return -LINUX_ENOMEM;
        capacity = KERNEL_PID_SLOTS;
    }
    int count = kernel_ptable_kill_targets(table, pid, target, targets, capacity);
    int64_t result = count < 0 ? count : -LINUX_ESRCH;
    int sent = 0;
    for (int i = 0; i < count; ++i) {
        int64_t error = kernel_process_may_signal(sender, table, session, &targets[i], (int)info->ssi_signo);
        if (!error && !targets[i].zombie)
            error = send_signal_canonical(sender, kind, targets[i].id, 0, info, &targets[i]);
        if (error) result = error;
        else sent = 1;
    }
    if (targets != &one) free(targets);
    return sent ? 0 : result;
}

static void interrupt_task(KernelTask *target) { darwin_guest_kick((DarwinGuestThread *)target); }

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = interrupt_task};
static const HostProc host_proc = {
    .route_signal = route_signal, .send_signal = send_signal, .send_guest_signal = send_guest_signal,
    .default_action = default_action,
};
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
    memset(native_core_wait, 0, sizeof(native_core_wait));
    task.reaped_for_core_user_ns = task.reaped_for_core_system_ns = 0;
    // The relay may have held these as the parent forked.
    atomic_store_explicit(&process.signalfds_lock, 0, memory_order_relaxed);
    pthread_mutex_init(&threads_lock, NULL);
    threads = current_thread;
    if (current_thread) {
        current_thread->next = NULL;
        current_thread->host = pthread_self();
        current_thread->task.tid = current_thread->tid = process.pid;
        if (process.host_user_namespaces) kernel_cred_adopt(&current_thread->task);
        atomic_store_explicit(&current_thread->kicked, 0, memory_order_relaxed);
        if (!exec_handoff) kernel_signal_on_fork(&current_thread->task, flags);
        kernel_seccomp_after_fork(&process, &current_thread->task);
        kernel_task_alone(&current_thread->task);
    }
    if (flags & KERNEL_CLONE_CLEAR_SIGHAND) {
        // XNU's SIGCHLD route also carries the guest's automatic reaping policy.
        task.may_auto_reap_children = 0;
        kernel_signal_route_all(&process);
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
    for (DarwinWaitChild *child = task.wait_children; child; child = child->next)
        child->owner = process.pid;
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
// for the instance (local_namespace.h). Carry the same resolved path the core checked to the
// launcher. An abstract name ("@name") has no resolved path.
// Returns 0 or a host errno, as socket.c expects.
static int local_socket_path(enum GuestLocalOperation op, int socket, const char *path, char *name,
                             const KernelPath *resolved) {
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
        char relative[ROOTFS_PATH_MAX];
        if (resolved) {
            if (resolved->mount->ops != &proxy_fs_ops) return ENOENT;
            const ProxyFs *fs = resolved->mount->fs;
            request.nodes[0] = (RootfsNode){(int)(intptr_t)resolved->node.handle, fs->mount};
            request.paths[0] = resolved->rest;
            // The broker uses a leading '@' to encode abstract names.
            if (resolved->rest[0] == '@') {
                int length = snprintf(relative, sizeof(relative), "./%s", resolved->rest);
                if (length < 0 || (size_t)length >= sizeof(relative)) return ENAMETOOLONG;
                request.paths[0] = relative;
            }
        }
        error = rootfs_call(task.broker, &request, &reply, &file);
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

static int system_root_file(const GuestFileDescription *file) {
    return file && darwin_file_owner(guest_file_resource(file)) == &task.mounts[ROOT_MOUNT];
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
    const ProxyFs *root = &task.mounts[ROOT_MOUNT];
    uint8_t executable[SHA256_DIGEST_BYTES], interpreter[SHA256_DIGEST_BYTES];
    program->darwin_platform_exec = readonly_text(&program->image) && readonly_text(&program->interpreter) &&
        !proxy_fs_measure_platform_code(root, guest_file_resource(program->exec.file), executable) &&
        !proxy_fs_measure_platform_code(root, guest_file_resource(program->interpreter_file), interpreter) &&
        kernel_program_matches_darwin_code(program, executable, interpreter);
    if (task.trace_fd >= 0)
        dprintf(task.trace_fd, "elfrun Darwin exec platform code verified=%d path=%s\n",
                program->darwin_platform_exec, program->exec.program);
}

static int prepare_program(KernelFiles *files, KernelProgram *program) {
    int error = kernel_program_prepare_darwin(files, program);
    if (!error && task.boot_code.verified && system_root_file(program->exec.file) &&
        system_root_file(program->interpreter_file))
        kernel_program_verify_darwin_storage(program, &task.boot_code);
    if (!error && program->darwin_macho && program->exec.file) measure_platform_code(program);
    return error;
}

static int64_t exec_guest(KernelTask *caller, const uint64_t args[6], const DarwinSpawnRequest *set_exec) {
    KernelProgram program = {0};
    KernelFiles *files = caller->syscall_host->kernel_files;
    int64_t result = kernel_exec_copy(files, task.memory, args[0], args[1], args[2], &program.exec);
    if (!result) result = prepare_program(files, &program);
    if (!result && program.darwin_macho && kernel_seccomp_mode(caller)) result = -LINUX_ENOEXEC;
    // The loader can only relocate an ET_DYN interpreter with no interpreter of its own.
    if (!result && program.image.interpreter && (program.interpreter.fixed || program.interpreter.interpreter))
        result = -LINUX_ENOEXEC;
    int ready = -1;
    if (!result && kernel_vfork_active(caller->process)) result = fork_inline_exec(caller, files, &ready);
    if (!result) result = task.exec(&program, set_exec);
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
    return error ? error : prepare_program(&task.kernel_files, program);
}

void darwin_guest_show_program(const KernelProgram *program) {
    kernel_program_show(&vfs, program);
    if (process.host_user_namespaces)
        kernel_ptable_set_program(kernel_cred_table(&process), process.pid, program->exec.path,
                                  program->exec.program, program->exec.argc, program->exec.argv,
                                  program->darwin_macho ? program->darwin_executable.uuid : NULL);
}

// The guest's mount table: the launcher's host directories, the kernel's file systems over them,
// and the lower layers below / (the default /etc files) and /dev (darwin_devices_ops).
static int mount_file_systems(void) {
    KernelFiles *files = &task.kernel_files;
    if (kernel_files_init(files, &task.files, GUEST_AARCH64, &darwin_io_hooks)) return -1;
    if (proxy_fs_mount(task.mounts, task.broker, files, &task.root_overlay, &task.boot_code)) return -1;
    unsigned builtins = KERNEL_BUILTIN_PROC | KERNEL_BUILTIN_DEV | KERNEL_BUILTIN_SYS | KERNEL_BUILTIN_TRACE |
                        KERNEL_BUILTIN_DARWIN_SHM;
    KernelPath udev;
    if (process.instance && !kernel_path_resolve(files, KERNEL_AT_FDCWD, "/run/udev", 0, &udev)) {
        kernel_path_release(&udev);
        builtins |= KERNEL_BUILTIN_UDEV;
    }
    kernel_builtin_init(&vfs, GUEST_AARCH64, builtins,
                        task.memory, &task.files, darwin_vfs_random, darwin_vfs_pid, darwin_vfs_ppid);
    if (process.instance) {
        if (kernel_builtin_join(&vfs, process.instance)) return -1;
        if (process.host_user_namespaces) vfs.proc.instance = process.instance;
        if (darwin_serial_devices(&vfs.dev.serial)) return -1;
        // Fork inherits these wrappers before the host assigns a child pid. Keeping the
        // description from open also lets the instance reap it after an abrupt exit.
        vfs.shm.track_regular_opens = 1;
    }
    vfs.proc.describe_host_fd = darwin_file_describe;
    vfs.dev.write_console = fixed_native_console_write;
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

static void checkpoint_lock(void *context) { pthread_mutex_lock(context); }
static void checkpoint_unlock(void *context) { pthread_mutex_unlock(context); }

int darwin_guest_init(GuestMemory *memory, int broker, int in_instance, DarwinGuestExec exec,
                      pthread_mutex_t *process_lock, int restoring, int trace_fd) {
    process = (KernelProcess){.machine = GUEST_AARCH64, .pid = getpid(), .abi = &guest_abi_aarch64,
                              .host = &host_system, .memory = memory, .host_process_control = 1};
    task.memory = memory;
    task.broker = broker;
    task.in_instance = in_instance;
    task.trace_fd = trace_fd;
    task.exec = exec;
    task.lock = process_lock;
    task.initial_pid = getpid();
    if (darwin_checkpoint_memory_active()) {
        static KernelBlockHooks hooks;
        hooks = (KernelBlockHooks){.unlock_before_sleep = checkpoint_unlock, .lock_after_sleep = checkpoint_lock,
                                   .ctx = process_lock};
        kernel_locks_init(&process.locks, KERNEL_LOCKS_HOST);
        process.locks.host = &hooks;
    }
    // The worker attached its bootstrap thread before choosing the guest identity.
    if (current_thread) kernel_task_alone(&current_thread->task);
    for (size_t i = 0; i < 16; ++i)
        task.rlimits[i][0] = task.rlimits[i][1] = UINT64_MAX;
    task.rlimits[3][0] = memory->stack.size;
    task.rlimits[7][0] = task.rlimits[7][1] = GUEST_FD_LIMIT;
    guest_fd_table_init(&task.files);
    if (in_instance) {
        if (darwin_instance_shared_attach(&shared_instance, broker)) return -1;
        shared_instance.unix_sockets.block = &darwin_io_hooks;
        process.instance = &shared_instance.instance;
        process.pid = shared_instance.processes.self;
        process.host_user_namespaces = !darwin_checkpoint_memory_active();
        if (process.host_user_namespaces && current_thread) {
            current_thread->task.tid = process.pid;
            kernel_cred_start(&current_thread->task);
        }
        memory->objects = process.instance->objects;
        process.instance->unix_host_handle = unix_host_handle;
        process.instance->open_handle = open_held_handle;
        // The instance shares open socket descriptions. Addresses still use host loopback.
        process.instance->loopback = NULL;
        if (!restoring) kernel_wake_service_arm(&shared_instance.wake, 1);
    }
    if (configure_egress(process.instance)) return -1;
    inherit_ignored_signals();
    kernel_process_sigchld_changed(&process);
    kernel_signal_route_all(&process);
    if (start_relay()) return -1;
    sockets = (GuestSockets){.memory = memory, .files = &task.files, .unlock = darwin_guest_unlock_for_wait, .lock = darwin_guest_lock_after_wait,
                             .local_path = in_instance ? local_socket_path : NULL,
                             .local_inode = in_instance ? local_socket_inode : NULL, .kernel_files = &task.kernel_files};
    host_events_init_with_fd(&task.files, &darwin_io_hooks, darwin_file_poll_fd);
    darwin_files_init(&(DarwinFileHost){.table = &task.files, .block = &darwin_io_hooks, .broker = broker,
                                        .in_instance = in_instance, .broken_pipe = broken_pipe});
    darwin_guest_host.native_memfd = !in_instance;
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
    if (task.in_instance) {
        restore->required_pid = process.pid;
        restore->process_host = getpid();
    }
}

int darwin_guest_checkpoint_restored(void) {
    if (!task.in_instance) return 0;
    kernel_wake_service_arm(&shared_instance.wake, 1);
    return (int)job_call((JobRequest){.operation = JOB_CHECKPOINT_RESTORED}, -1, NULL);
}

void darwin_guest_checkpoint_rejected(void) {
    if (task.in_instance) (void)job_call((JobRequest){.operation = JOB_CHECKPOINT_REJECTED}, -1, NULL);
}

static void release_wait_child(DarwinWaitChild **entry) {
    DarwinWaitChild *child = *entry;
    *entry = child->next;
    if (child->core_wait) --task.core_wait_children;
    if (child->exit_watch)
        kernel_ptable_take_native_exit(&shared_instance.processes, process.pid, child->exit_watch, NULL);
    free(child);
}

static void forget_wait_child(pid_t pid) {
    DarwinWaitChild **entry = &task.wait_children;
    while (*entry && (*entry)->pid != pid) entry = &(*entry)->next;
    if (*entry) release_wait_child(entry);
}

// XNU's automatically reaped children do not generate SIGCHLD. Ordinary native
// waits remove the watch under the worker lock before this collector sees NOTE_REAP.
static void post_native_autoreap(DarwinWaitChild *child) {
    const int signal = 17; // Linux SIGCHLD
    int status = child->exit_status;
    LinuxSignalfdSiginfo info = {
        .ssi_signo = (uint32_t)signal,
        .ssi_code = WIFEXITED(status) ? CLD_EXITED : WCOREDUMP(status) ? CLD_DUMPED : CLD_KILLED,
        .ssi_status = WIFEXITED(status) ? WEXITSTATUS(status) : darwin_darwin_to_linux_sig(WTERMSIG(status)),
    };
    int send = kernel_ptable_take_native_exit(&shared_instance.processes, process.pid, child->exit_watch, &info);
    child->exit_watch = 0;
    if (send) post_child_signal(&info);
}

static uint64_t usage_ns(struct timeval time) {
    return (uint64_t)time.tv_sec * UINT64_C(1000000000) + (uint64_t)time.tv_usec * 1000;
}

static void reap_core_child(pid_t pid) {
    struct rusage usage;
    pid_t result;
    do result = wait4(pid, NULL, 0, &usage); while (result < 0 && errno == EINTR);
    if (result > 0) {
        task.reaped_for_core_user_ns += usage_ns(usage.ru_utime);
        task.reaped_for_core_system_ns += usage_ns(usage.ru_stime);
    }
}

// The SIGCHLD the table published for this process, handed over by core as on the Linux worker.
static void receive_child_signals(void) {
    if (!task.in_instance) return;
    enum { LINUX_SIGCHLD = 17 };
    pthread_mutex_lock(&threads_lock);
    kernel_signal_receive_children(&shared_instance.processes, &process, child_signal_recipient(LINUX_SIGCHLD));
    pthread_mutex_unlock(&threads_lock);
}

// XNU waitid supplies job-control transitions while this worker is
// the native creator. The supervisor's kevent continues to own terminal status.
static void collect_core_child_jobs(void) {
    if (!task.core_wait_children) return;
    for (DarwinWaitChild *child = task.wait_children; child; child = child->next) {
        if (!child->core_identity) continue;
        for (;;) {
            siginfo_t event = {0};
            int result = waitid(P_PID, (id_t)child->pid, &event, WSTOPPED | WCONTINUED | WNOHANG);
            if (result && errno == EINTR) continue;
            if (result) break;
            if (event.si_code == CLD_STOPPED) {
                kernel_ptable_observe_child_job(&shared_instance.processes, child->pid, child->core_identity,
                                                darwin_darwin_to_linux_sig(event.si_status));
            } else if (event.si_code == CLD_CONTINUED) {
                // XNU can omit si_pid for this event. The P_PID filter supplies it.
                kernel_ptable_observe_child_job(&shared_instance.processes, child->pid, child->core_identity, 0);
            } else {
                break;
            }
        }
    }
}

void darwin_guest_service_children(void) {
    pthread_mutex_lock(task.lock);
    collect_core_child_jobs();
    receive_child_signals();
    fixed_native_poll_mach_locked();
    pthread_mutex_unlock(task.lock);
}

void darwin_guest_after_fork_ready(void) {
    GuestMemory *memory = task.memory;
    size_t retained = 0;
    for (size_t i = 0; i < memory->region_count; ++i) {
        GuestRegion region = memory->regions[i];
        if (!(region.permissions & GUEST_DONTFORK)) {
            memory->regions[retained++] = region;
            continue;
        }
        exec_invalidate(region.start.value, region.size);
        if (darwin_guest_unmap(guest_memory_data(memory, region.start.value), region.size)) _exit(125);
    }
    memory->region_count = retained;
    if (task.in_instance) kernel_wake_service_arm(&shared_instance.wake, 1);
}

static void collect_child_events(void) {
    if (task.child_events < 0) return;
    struct kevent events[16];
    const struct timespec now = {0};
    int count;
    int changed = 0;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    do {
        count = kevent(task.child_events, NULL, 0, events, 16, &now);
        for (int index = 0; index < count; ++index) {
            const struct kevent *event = &events[index];
            uint64_t identity = (uintptr_t)event->udata;
            DarwinWaitChild **entry = &task.wait_children;
            while (*entry && ((*entry)->exit_watch != identity || (*entry)->pid != (pid_t)event->ident))
                entry = &(*entry)->next;
            if (!*entry || (event->flags & EV_ERROR)) continue;
            DarwinWaitChild *child = *entry;
            if (child->core_wait) {
                // The supervisor has its own exit watch. This only disposes of
                // the native child, which must not enter the guest's wait path.
                reap_core_child(child->pid);
                release_wait_child(entry);
                continue;
            }
            if (event->fflags & NOTE_EXITSTATUS) {
                child->exited = 1;
                child->exit_status = (int)event->data;
            }
            if (event->fflags & NOTE_REAP) {
                if (child->exited) post_native_autoreap(child);
                release_wait_child(entry);
            }
            changed = 1;
        }
    } while (count > 0 || (count < 0 && errno == EINTR));
#pragma clang diagnostic pop
    if (changed) {
        atomic_fetch_add_explicit(&process.signal_events, 1, memory_order_release);
        signal_posted(&process);
    }
}

static void *relay_child_events(void *argument) {
    struct pollfd ready = {.fd = (int)(intptr_t)argument, .events = POLLIN};
    for (;;) {
        int count = poll(&ready, 1, -1);
        if (count < 0 && errno == EINTR) continue;
        if (count < 0 || !(ready.revents & POLLIN)) return NULL;
        pthread_mutex_lock(task.lock);
        collect_child_events();
        pthread_mutex_unlock(task.lock);
    }
}

static int watch_native_child(pid_t pid, int32_t guest, uint64_t core_identity) {
    if (!process.host_user_namespaces) return 0;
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
    collect_child_events();
    // The newest child is still parked. Its previous process incarnation may
    // have left a queued event for the same native PID.
    DarwinWaitChild *child = task.wait_children;
    struct kevent change;
    if (child->core_wait) {
        child->core_identity = core_identity;
        EV_SET(&change, (uintptr_t)pid, EVFILT_PROC, EV_ADD | EV_ONESHOT, NOTE_EXIT, 0, NULL);
        return kevent(task.child_events, &change, 1, NULL, 0, NULL) ? -darwin_linux_errno(errno) : 0;
    }
    int error = kernel_ptable_watch_native_exit(&shared_instance.processes, process.pid, guest, pid, &child->exit_watch);
    if (error) return error;
#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wdeprecated-declarations"
    EV_SET(&change, (uintptr_t)pid, EVFILT_PROC, EV_ADD, NOTE_EXIT | NOTE_EXITSTATUS | NOTE_REAP, 0,
           (void *)(uintptr_t)child->exit_watch);
#pragma clang diagnostic pop
    return kevent(task.child_events, &change, 1, NULL, 0, NULL) ? -darwin_linux_errno(errno) : 0;
}

static void prune_wait_children(void) {
    DarwinWaitChild **entry = &task.wait_children;
    while (*entry) {
        DarwinWaitChild *child = *entry;
        siginfo_t status = {0};
        if (!child->exit_watch && !child->core_wait &&
            waitid(P_PID, (id_t)child->pid, &status, WEXITED | WNOWAIT | WNOHANG) && errno == ECHILD) {
            release_wait_child(entry);
        } else {
            entry = &child->next;
        }
    }
}

// If mask is supplied, the parent restores it here and the child restores it after setup.
static pid_t fork_wait_child(int32_t owner, sigset_t *mask, int core_wait) {
    collect_child_events();
    if (task.may_auto_reap_children) prune_wait_children();
    DarwinWaitChild *child = malloc(sizeof(*child));
    if (!child) { errno = ENOMEM; return -1; }
    if (mask) {
        sigset_t all;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, mask);
    }
    pid_t pid = fork();
    int error = errno;
    if (pid > 0) {
        *child = (DarwinWaitChild){.next = task.wait_children, .pid = pid, .pgid = getpgrp(), .owner = owner,
                                  .core_wait = core_wait};
        task.wait_children = child;
        task.core_wait_children += !!core_wait;
        if ((unsigned)pid < DARWIN_NATIVE_PID_LIMIT) {
            uint64_t bit = UINT64_C(1) << (pid % 64);
            if (core_wait) atomic_fetch_or_explicit(&native_core_wait[pid / 64], bit, memory_order_relaxed);
            else atomic_fetch_and_explicit(&native_core_wait[pid / 64], ~bit, memory_order_relaxed);
        }
    } else {
        free(child);
        if (!pid) {
            // The kqueue is not inherited, and the copied watches belong to the parent.
            task.child_events = -1;
            task.core_wait_children = 0;
            while (task.wait_children) {
                DarwinWaitChild *copied = task.wait_children;
                task.wait_children = copied->next;
                free(copied);
            }
        }
    }
    if (pid && mask) pthread_sigmask(SIG_SETMASK, mask, NULL);
    errno = error;
    return pid;
}

static int wait_child_matches(DarwinWaitChild *child, idtype_t type, id_t id, int32_t owner) {
    if (child->core_wait || (owner && child->owner != owner)) return 0;
    if (type == P_ALL) return 1;
    if (type == P_PID) return child->pid == (pid_t)id;
    pid_t pgid = getpgid(child->pid);
    if (pgid >= 0) child->pgid = pgid;
    return child->pgid == (pid_t)id;
}

static int wait_recheck(KernelTask *caller, uint32_t seen) {
    if (kernel_signal_deliverable(caller)) return -LINUX_EINTR;
    // SIGCHLD normally wakes the waiter. Resample when the signal is ignored.
    int64_t recheck_ns = 20000000;
    wait_signal(&process, seen, &recheck_ns);
    return 0;
}

static int wait4_sample_owned(KernelTask *caller, int32_t owner, int pid, int flags, int *status, struct rusage *usage) {
    idtype_t type = pid > 0 ? P_PID : pid == -1 ? P_ALL : P_PGID;
    id_t id = (id_t)(pid == 0 ? getpgrp() : pid < -1 ? -pid : pid);
    int found = 0;
    for (DarwinWaitChild *child = task.wait_children; child; child = child->next) {
        if (!wait_child_matches(child, type, id, owner)) continue;
        pid_t result = wait4(child->pid, status, flags | WNOHANG, usage);
        if (result > 0) return result;
        if (!result) found = 1;
        else if (errno != ECHILD) {
            if (errno != EINTR || kernel_signal_deliverable(caller)) return -darwin_linux_errno(errno);
            found = 1;
        }
    }
    return found ? 0 : -LINUX_ECHILD;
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

static int wait_selects_native_children(uint32_t options) {
    // Every native child is currently created by host fork, with a guest SIGCHLD exit signal.
    return (options & (KERNEL_WALL | KERNEL_WCLONE)) != (uint32_t)KERNEL_WCLONE;
}

static int wait_guest(int pid, uint64_t address, uint32_t options, uint64_t usage) {
    const uint32_t allowed = KERNEL_WNOHANG | KERNEL_WUNTRACED | KERNEL_WCONTINUED |
                             KERNEL_WNOTHREAD | KERNEL_WCLONE | KERNEL_WALL;
    if (options & ~allowed) return -LINUX_EINVAL;
    if (pid == INT32_MIN) return -LINUX_ESRCH;
    collect_child_events();
    receive_child_signals();
    KernelTask *caller = kernel_current;
    KernelProcessTable *table = kernel_cred_table(&process);
    int32_t requested = pid;
    KernelWaitSelector selector = kernel_wait4_selector(requested);
    if (pid > 0 && !(pid = kernel_ptable_pid_resolve(table, process.pid, pid))) return -LINUX_ECHILD;
    KernelPidRecord virtual_child;
    int core_only = 0;
    if (table && pid > 0 && !kernel_ptable_get(table, pid, &virtual_child)) {
        core_only = kernel_pid_wait_in_core(&virtual_child);
        if (!core_only) pid = (int32_t)virtual_child.host;
    }
    int mixed = table && process.host_user_namespaces && (selector.kind != KERNEL_WAIT_PID || core_only);
    int native = !core_only && wait_selects_native_children(options);
    if (!mixed && !native) return -LINUX_ECHILD;
    if (pid < -1 && kernel_ptable_pidns_id(table, process.pid)) {
        int32_t group = kernel_ptable_group_resolve(table, process.pid, -pid);
        if (!group) return -LINUX_ECHILD;
        pid = -group;
    }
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
    int owned = (options & KERNEL_WNOTHREAD) != 0;
    int32_t owner = owned ? caller->tid : process.pid;
    int probe_flags = flags | (mixed || task.child_events >= 0 ? WNOHANG : 0);
    pid_t result;
    for (;;) {
        uint32_t seen = atomic_load(&process.signal_events);
        int32_t local = -LINUX_ECHILD;
        if (mixed) {
            KernelWaitResult got;
            local = kernel_ptable_wait_core(table, owner, selector, options | KERNEL_WEXITED, &got);
            receive_child_signals();
            if (local > 0) return (int)kernel_wait4_output(task.memory, address, usage, &got);
        }
        if (!native) {
            result = -LINUX_ECHILD;
        } else if (owned || task.core_wait_children) {
            result = wait4_sample_owned(caller, owned ? caller->tid : 0, pid, probe_flags, &status, usage ? &ru : NULL);
        } else {
            if (!(probe_flags & WNOHANG)) darwin_guest_unlock_for_wait();
            result = wait4(pid, &status, probe_flags, usage ? &ru : NULL);
            if (result < 0) result = -darwin_linux_errno(errno);
            if (!(probe_flags & WNOHANG)) darwin_guest_lock_after_wait();
        }
        if (result == -LINUX_ECHILD) {
            collect_child_events();
            if (!local) result = 0;
        }
        if (result == -LINUX_EINTR && !kernel_signal_deliverable(caller)) continue;
        if (result || (flags & WNOHANG)) break;
        int error = wait_recheck(caller, seen);
        if (error) return error;
    }
    if (result < 0) return result;
    int32_t guest = result > 0 ? kernel_ptable_pid_of_host(table, result) : 0;
    int32_t visible = kernel_ptable_pid_visible(table, process.pid, guest ? guest : result);
    if (result && (WIFEXITED(status) || WIFSIGNALED(status))) {
        forget_wait_child(result);
        darwin_instance_shared_reaped(&shared_instance, result, status);
    }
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
    if (result && usage && copy_guest_rusage(usage, &ru)) return -LINUX_EFAULT;
    return visible;
}

// XNU still counts an unreaped zombie in a stop/continue-only wait. Peek
// at exit status to check eligibility without taking the later exit report.
static int waitid_live_children(idtype_t type, id_t id) {
    const int peek = WEXITED | WNOHANG | WNOWAIT;
    siginfo_t exited = {0};
    if (waitid(type, id, &exited, peek)) return -darwin_linux_errno(errno);
    if (!exited.si_pid) return 1;
    if (type == P_PID) return 0;

    for (DarwinWaitChild *child = task.wait_children; child; child = child->next) {
        if (!wait_child_matches(child, type, id, 0)) continue;
        exited = (siginfo_t){0};
        if (waitid(P_PID, (id_t)child->pid, &exited, peek)) {
            if (errno == ECHILD) continue; // another waiter collected it
            return -darwin_linux_errno(errno);
        }
        if (!exited.si_pid) return 1;
    }
    return 0;
}

static int waitid_native(idtype_t type, id_t id, int flags, siginfo_t *status) {
    if (waitid(type, id, status, flags)) return -darwin_linux_errno(errno);
    if (type == P_PID && status->si_code == CLD_CONTINUED) status->si_pid = (pid_t)id;
    return 0;
}

static int waitid_sample(idtype_t type, id_t id, int flags, siginfo_t *status) {
    flags |= WNOHANG;
    if (!(flags & WCONTINUED) || type == P_PID) return waitid_native(type, id, flags, status);
    if (flags & (WSTOPPED | WEXITED)) {
        int error = waitid_native(type, id, flags & ~WCONTINUED, status);
        if (error || status->si_pid) return error;
    }
    // XNU's CLD_CONTINUED payload does not always identify the resumed child.
    // Query each candidate by PID so its identity is known at the host boundary.
    int continued = WCONTINUED | WNOHANG | (flags & WNOWAIT);
    for (DarwinWaitChild *child = task.wait_children; child; child = child->next) {
        if (!wait_child_matches(child, type, id, 0)) continue;
        int error = waitid_native(P_PID, (id_t)child->pid, continued, status);
        if (error == -LINUX_ECHILD) continue;
        if (error || status->si_pid) return error;
    }
    return 0;
}

static int waitid_sample_owned(idtype_t type, id_t id, int32_t owner, int flags, siginfo_t *status) {
    int found = 0;
    for (DarwinWaitChild *child = task.wait_children; child; child = child->next) {
        if (!wait_child_matches(child, type, id, owner)) continue;
        int error = waitid_native(P_PID, (id_t)child->pid, flags | WNOHANG, status);
        if (error == -LINUX_ECHILD) continue;
        if (error || status->si_pid) return error;
        int live = flags & WEXITED ? 1 : waitid_live_children(P_PID, (id_t)child->pid);
        if (live < 0 && live != -LINUX_ECHILD) return live;
        if (live > 0) found = 1;
    }
    return found ? 0 : -LINUX_ECHILD;
}

static int waitid_events(KernelTask *caller, idtype_t type, id_t id, int32_t owner, int flags, siginfo_t *status) {
    for (;;) {
        uint32_t seen = atomic_load(&process.signal_events);
        int scoped = owner || task.core_wait_children;
        int result = scoped ? waitid_sample_owned(type, id, owner, flags, status)
                           : waitid_sample(type, id, flags, status);
        if (!result) {
            if (status->si_pid) return 0;
            result = scoped || (flags & WEXITED) ? 1 : waitid_live_children(type, id);
            if (!result) return -LINUX_ECHILD;
        }
        if (result < 0) {
            if (result != -LINUX_EINTR || kernel_signal_deliverable(caller)) return result;
            continue;
        }
        if (flags & WNOHANG) return 0;
        int error = wait_recheck(caller, seen);
        if (error) return error;
    }
}

static int waitid_select(KernelTask *caller, idtype_t type, id_t id, int32_t owner, int flags, siginfo_t *status) {
    if (owner || task.core_wait_children || !(flags & WEXITED) || (type != P_PID && (flags & WCONTINUED)))
        return waitid_events(caller, type, id, owner, flags, status);
    for (;;) {
        if (!(flags & WNOHANG)) darwin_guest_unlock_for_wait();
        int error = waitid_native(type, id, flags, status);
        if (!(flags & WNOHANG)) darwin_guest_lock_after_wait();
        if (error != -LINUX_EINTR || kernel_signal_deliverable(caller)) return error;
    }
}

static int waitid_exited(const siginfo_t *status) {
    return status->si_code == CLD_EXITED || status->si_code == CLD_KILLED || status->si_code == CLD_DUMPED;
}

static struct timeval usage_time(uint64_t ns) {
    return (struct timeval){.tv_sec = (time_t)(ns / 1000000000), .tv_usec = (suseconds_t)(ns / 1000 % 1000000)};
}

static uint64_t guest_native_usage(struct timeval time, uint64_t relayed) {
    uint64_t native = usage_ns(time);
    return native > relayed ? native - relayed : 0;
}

static int waitid_with_usage(KernelTask *caller, idtype_t type, id_t id, int32_t owner, int flags,
                             siginfo_t *status, struct rusage *usage) {
    for (;;) {
        *status = (siginfo_t){0};
        int error = waitid_select(caller, type, id, owner, flags | WNOWAIT, status);
        if (error || !status->si_pid) return error;
        pid_t pid = status->si_pid;
        if (waitid_exited(status) && !(flags & WNOWAIT)) {
            // A consuming exit wait gets exact counters and reaps that specific child in one call.
            pid_t reaped = wait4(pid, NULL, WNOHANG, usage);
            if (reaped > 0) return 0;
            if (reaped < 0 && errno != ECHILD) return -darwin_linux_errno(errno);
            continue;
        }

        // A live event or WNOWAIT must keep the child waitable while sampling its counters.
        DarwinChildCpuTimes sample;
        int sample_error = darwin_child_cpu_times(task.in_instance ? task.broker : -1, pid, &sample);
        int event = waitid_exited(status) ? WEXITED : status->si_code == CLD_CONTINUED ? WCONTINUED : WSTOPPED;
        siginfo_t current = {0};
        int keep = sample_error ? WNOWAIT : flags & WNOWAIT;
        error = waitid_native(P_PID, (id_t)pid, event | WNOHANG | keep, &current);
        if (error == -LINUX_ECHILD || (!error && !current.si_pid)) continue;
        if (error || sample_error) return error ? error : -darwin_linux_errno(sample_error);
        *status = current;
        usage->ru_utime = usage_time(sample.user_ns);
        usage->ru_stime = usage_time(sample.system_ns);
        return 0;
    }
}

static int waitid_guest(KernelTask *caller, const uint64_t args[6]) {
    uint32_t options = (uint32_t)args[3];
    const unsigned kinds = KERNEL_WEXITED | KERNEL_WUNTRACED | KERNEL_WCONTINUED;
    const uint32_t allowed = kinds | KERNEL_WNOHANG | KERNEL_WNOWAIT | KERNEL_WNOTHREAD | KERNEL_WCLONE | KERNEL_WALL;
    if (!(options & kinds) || (options & ~allowed))
        return -LINUX_EINVAL;
    if (args[2] && guest_memory_prefix(task.memory, (GuestAddress){args[2]}, sizeof(LinuxSigInfo), GUEST_WRITE)
                   != sizeof(LinuxSigInfo)) return -LINUX_EFAULT;
    collect_child_events();
    receive_child_signals();
    KernelProcessTable *table = kernel_cred_table(&process);
    KernelWaitSelector selector;
    int error = kernel_waitid_selector(args[0], (int32_t)args[1], &selector);
    if (error) return error;
    idtype_t type;
    int32_t id = selector.id;
    int core_only = 0;
    switch (selector.kind) {
    case KERNEL_WAIT_ANY: type = P_ALL; break;
    case KERNEL_WAIT_PID: {
        type = P_PID;
        id = kernel_ptable_pid_resolve(table, process.pid, id);
        if (!id) return -LINUX_ECHILD;
        KernelPidRecord child;
        if (table && !kernel_ptable_get(table, id, &child)) {
            core_only = kernel_pid_wait_in_core(&child);
            if (!core_only) id = (int32_t)child.host;
        }
        break;
    }
    case KERNEL_WAIT_PGID:
        type = P_PGID;
        if (!id) id = getpgrp();
        else if (!(id = kernel_ptable_group_resolve(table, process.pid, id))) return -LINUX_ECHILD;
        break;
    default: return -LINUX_EINVAL;
    }
    int mixed = table && process.host_user_namespaces && (selector.kind != KERNEL_WAIT_PID || core_only);
    int native = !core_only && wait_selects_native_children(options);
    if (!mixed && !native) return -LINUX_ECHILD;
    int flags = (options & KERNEL_WNOHANG ? WNOHANG : 0) | (options & KERNEL_WNOWAIT ? WNOWAIT : 0) |
                (options & KERNEL_WEXITED ? WEXITED : 0) | (options & KERNEL_WUNTRACED ? WSTOPPED : 0) |
                (options & KERNEL_WCONTINUED ? WCONTINUED : 0);
    siginfo_t status = {0};
    struct rusage usage = {0};
    int32_t owner = options & KERNEL_WNOTHREAD ? caller->tid : 0;
    int sample = mixed || task.child_events >= 0;
    int probe_flags = flags | (sample ? WNOHANG : 0);
    for (;;) {
        uint32_t seen = atomic_load(&process.signal_events);
        int32_t local = -LINUX_ECHILD;
        if (mixed) {
            KernelWaitResult got;
            local = kernel_ptable_wait_core(table, owner ? owner : process.pid, selector, options, &got);
            receive_child_signals();
            if (local > 0) return (int)kernel_waitid_output(task.memory, args[2], args[4], &got);
        }
        status = (siginfo_t){0};
        error = !native ? -LINUX_ECHILD
                : args[4] ? waitid_with_usage(caller, type, (id_t)id, owner, probe_flags, &status, &usage)
                          : waitid_select(caller, type, (id_t)id, owner, probe_flags, &status);
        if (error == -LINUX_ECHILD) {
            collect_child_events();
            if (!local) error = 0;
        }
        if (error) return error;
        if (status.si_pid || !sample || (flags & WNOHANG)) break;
        error = wait_recheck(caller, seen);
        if (error) return error;
    }
    LinuxSignalfdSiginfo info = {0};
    if (status.si_pid) {
        enum { LINUX_SIGCHLD = 17, LINUX_SIGCONT = 18 };
        int32_t guest = kernel_ptable_pid_of_host(table, status.si_pid);
        if (!guest) guest = status.si_pid;
        int32_t visible = kernel_ptable_pid_visible(table, process.pid, guest);
        int value = status.si_status;
        if (status.si_code == CLD_CONTINUED) value = LINUX_SIGCONT;
        else if (status.si_code != CLD_EXITED)
            value = darwin_darwin_to_linux_sig(value);
        info = (LinuxSignalfdSiginfo){.ssi_signo = LINUX_SIGCHLD, .ssi_code = status.si_code, .ssi_pid = (uint32_t)visible,
                                     .ssi_status = value};
        KernelPidRecord child;
        if (table && !kernel_ptable_get(table, guest, &child))
            info.ssi_uid = kernel_cred_guest_id(caller, KERNEL_UID_MAP, child.cred.uid);
        if (!(flags & WNOWAIT) && waitid_exited(&status)) {
            int wait_status = status.si_code == CLD_EXITED ? value << 8 : value | (status.si_code == CLD_DUMPED ? 128 : 0);
            forget_wait_child(status.si_pid);
            darwin_instance_shared_reaped(&shared_instance, status.si_pid, wait_status);
        }
        if (args[4] && copy_guest_rusage(args[4], &usage)) return -LINUX_EFAULT;
    }
    if (args[2]) {
        LinuxSigInfo wire;
        kernel_siginfo_encode(&info, &wire);
        if (guest_copy_out(task.memory, args[2], &wire, sizeof(wire))) return -LINUX_EFAULT;
    }
    return 0;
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
    if (kernel_tmpfs_is_memfd(resource) || kernel_tmpfs_is_darwin_shm(resource))
        return kernel_tmpfs_object_map(resource, args, checkpoint_map, &space);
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

int darwin_guest_lower_file(int fd) {
    const GuestFdResource *file = guest_fd_get(&task.files, fd);
    return file && darwin_file_owner(file) == &task.mounts[ROOT_MOUNT];
}

int darwin_guest_trace_fd(void) { return task.trace_fd; }

int darwin_guest_root_device_status(uint64_t *status) {
    RootfsRequest request = {.query = ROOTFS_ROOT_DEVICE_STATUS,
                             .nodes = {{-1, ROOT_MOUNT}, {-1, ROOT_MOUNT}}, .socket = -1};
    RootfsReply reply;
    int file;
    int error = rootfs_call(task.broker, &request, &reply, &file);
    if (!error) *status = reply.root_device_status;
    return -error;
}

int darwin_guest_sandbox_builtin(const char *name, uint8_t *output, size_t *size) {
    // Open the configured lower root directly, even if the guest has an overlay.
    const RootfsRequest request = {
        .query = ROOTFS_OPEN, .nodes = {{-1, ROOT_MOUNT}, {-1, ROOT_MOUNT}}, .socket = -1,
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

    const GuestFdResource *res = !is_anon && files ? guest_fd_get(files, (int)(uint32_t)args[4]) : NULL;
    if (!is_anon) {
        if (!source && !res) return -LINUX_EBADF;
        mapping.fd = source ? (int)source->host_file : darwin_file_mappable(res);
        mapping.offset = args[5];
        // A file whose bytes are a memory object (a tmpfs file) maps the object, a file of the
        // host's, by what the guest's open file allows.
        int object_access = source ? (source->writable ? O_RDWR : O_RDONLY) : -1;
        if (mapping.fd < 0 && res && res->ops && res->ops->memory_object && res->ops->get_flags) {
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
    if (process.darwin.platform_code != DARWIN_PLATFORM_CODE_UNKNOWN && (args[2] & 4)) {
        const ProxyFs *lower = &task.mounts[ROOT_MOUNT];
        int readonly = !is_shared && !source && res && !(args[2] & 2) && darwin_file_owner(res) == lower;
        // Stock dyld probes each cache file with a private RX view of its first page.
        int cache_probe = readonly && args[2] == 5 && !args[5] && size == task.memory->page_size &&
                          darwin_shared_cache_platform_header(mapping.fd, size);
        if (!cache_probe && (!readonly || proxy_fs_verify_platform_text(lower, res, mapping.offset, size)))
            kernel_darwin_set_platform_code(&process, DARWIN_PLATFORM_CODE_UNKNOWN);
    }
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
    if (is_shared) exec_invalidate((uintptr_t)address, size);
    return (intptr_t)address;
}

int64_t darwin_guest_map_shared_object(const MmSource *source, uint64_t offset, uint64_t size, unsigned protection) {
    const uint64_t args[6] = {0, size, protection, 1, UINT64_MAX, offset};
    if (darwin_checkpoint_memory_active()) {
        MmSpace space = darwin_checkpoint_memory_space(task.memory);
        return mm_map(&space, args, source);
    }
    return map_guest_backing(NULL, args, source);
}

static int64_t map_guest(GuestFdTable *files, const uint64_t args[6]) {
    const GuestFdResource *resource = args[3] & LINUX_MAP_ANONYMOUS ? NULL :
                                      guest_fd_get(files, (int)(uint32_t)args[4]);
    if (resource && (kernel_tmpfs_is_memfd(resource) || kernel_tmpfs_is_darwin_shm(resource)))
        return kernel_tmpfs_object_map(resource, args, map_guest_backing, files);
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
    int changed_code = 0;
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
            if ((protection && (region.permissions & GUEST_NO_ACCESS)) ||
                ((protection & 2) && (region.permissions & GUEST_SHARED_NO_WRITE)) ||
                ((protection & 4) && (region.permissions & GUEST_NO_EXEC))) {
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
    if (changed_code) kernel_darwin_set_platform_code(&process, DARWIN_PLATFORM_CODE_UNKNOWN);
    exec_invalidate(start, size);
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

    if (perms & GUEST_EXEC) kernel_darwin_set_platform_code(&process, DARWIN_PLATFORM_CODE_UNKNOWN);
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
        exec_invalidate(new_addr, a_new);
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

static int64_t fork_guest(KernelTask *caller, uint64_t flags) {
    int clear_sighand = !!(flags & KERNEL_CLONE_CLEAR_SIGHAND);
    int core_wait = (flags & KERNEL_CLONE_PARENT) || (flags & KERNEL_CSIGNAL) != 17;
    sigset_t previous;
    sigset_t *mask = clear_sighand || core_wait ? &previous : NULL;
    if (!task.in_instance) {
        if (core_wait) return -LINUX_EINVAL;
        pid_t child = fork_wait_child(caller->tid, mask, 0);
        if (!child) {
            kernel_files_after_fork(&task.kernel_files, 1);
            kernel_epoll_forked(host_events_registry());
            darwin_futex_reset_after_fork();
            signals_after_fork(getpid(), 0, flags);
            kernel_sysvipc_after_fork();
            if (mask) pthread_sigmask(SIG_SETMASK, mask, NULL);
        }
        return child < 0 ? -darwin_linux_errno(errno) : child;
    }
    int prepared = prepare_fork_poll_descriptions(&task.files);
    if (prepared) return prepared;
    int ready[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, ready)) return -darwin_linux_errno(errno);
    pid_t child = fork_wait_child(caller->tid, mask, core_wait);
    if (!child) {
        close(ready[1]);
        char byte;
        ssize_t result;
        do { result = read(ready[0], &byte, sizeof(byte)); } while (result < 0 && errno == EINTR);
        close(ready[0]);
        if (result != sizeof(byte)) _exit(125);
        shared_instance.processes.self = getpid();
        shared_instance.processes.lock_host = shared_instance.processes.self;
        kernel_local_instance_forked(&shared_instance);
        kernel_epoll_forked(host_events_registry());
        kernel_files_after_fork(&task.kernel_files, 1);
        darwin_futex_reset_after_fork();
        signals_after_fork(getpid(), 0, flags);
        kernel_sysvipc_after_fork();
        if (mask) pthread_sigmask(SIG_SETMASK, mask, NULL);
        return 0;
    }
    int error = errno;
    close(ready[0]);
    JobRequest registration = {.operation = JOB_FORK, .target = child,
                               .fork_options = flags & KERNEL_CLONE_PARENT ? JOB_FORK_INHERIT_PARENT : 0};
    int64_t result = child < 0 ? -darwin_linux_errno(error) : 0;
    if (!result && !core_wait) result = job_call(registration, -1, NULL);
    int registered = 0;
    if (!result) {
        unsigned options = clear_sighand ? KERNEL_CHILD_CLEAR_SIGHAND : 0;
        if (core_wait) options |= KERNEL_CHILD_CORE_WAIT;
        if (flags & KERNEL_CLONE_PARENT) options |= KERNEL_CHILD_INHERIT_PARENT;
        int added = kernel_ptable_add_child(&shared_instance.processes, child, caller->tid,
                                            (int)(flags & KERNEL_CSIGNAL), child, options);
        if (added < 0) result = added;
        else {
            registered = 1;
            if (process.host_user_namespaces)
                result = kernel_ptable_set_cred(&shared_instance.processes, child, kernel_task_cred(caller));
            if (!result && (flags & KERNEL_CLONE_NEWUSER)) {
                KernelCredentials cred;
                result = kernel_ptable_new_user_namespace(&shared_instance.processes, child, &cred);
            }
            if (!result && (flags & KERNEL_CLONE_NEWPID))
                result = kernel_ptable_new_pid_namespace(&shared_instance.processes, child, process.pid);
            if (!result) result = kernel_files_fork_prepare(&task.kernel_files, child, 0);
            if (!result) result = kernel_objects_fork(task.memory, child, 0);
            if (!result && core_wait) {
                KernelPidRecord record;
                result = kernel_ptable_get(&shared_instance.processes, child, &record);
                if (!result) registration.exit_identity = record.identity;
            }
            if (!result) result = watch_native_child(child, child, registration.exit_identity);
            if (!result && core_wait) result = job_call(registration, -1, NULL);
        }
    }
    if (!result) {
        char byte = 0;
        ssize_t written;
        do { written = send(ready[1], &byte, sizeof(byte), MSG_NOSIGNAL); } while (written < 0 && errno == EINTR);
        if (written != sizeof(byte)) result = -darwin_linux_errno(errno);
    }
    close(ready[1]);
    if (child > 0 && result < 0) {
        while (waitpid(child, NULL, 0) < 0 && errno == EINTR) {}
        forget_wait_child(child);
        if (registered) darwin_instance_shared_reaped(&shared_instance, child, 0);
        if (registration.exit_identity) darwin_instance_ack_exit(child, child, registration.exit_identity);
    }
    return result < 0 ? result : kernel_ptable_pid_visible(&shared_instance.processes, process.pid, child);
}

int64_t darwin_guest_spawn(KernelTask *caller, const DarwinSpawnRequest *request) {
    if (darwin_checkpoint_memory_active()) return -LINUX_EOPNOTSUPP;
    if (request->set_exec) {
        if (!fixed_native_exec_ready() || kernel_vfork_active(caller->process)) return -LINUX_EOPNOTSUPP;
        return exec_guest(caller, request->exec, request);
    }
    int outcome[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, outcome)) return -darwin_linux_errno(errno);
    int64_t pid = fork_guest(caller, 17); // Linux SIGCHLD, in the existing process table
    if (!pid) {
        close(outcome[0]);
        fixed_native_fork_child(0);
        int error = kernel_darwin_spawn_apply(caller, &darwin_guest_host, request);
        if (!error) error = (int)exec_guest(caller, request->exec, NULL);
        ssize_t written;
        do { written = send(outcome[1], &error, sizeof(error), MSG_NOSIGNAL); }
        while (written < 0 && errno == EINTR);
        close(outcome[1]);
        if (error || written != sizeof(error)) _exit(126);
        return 0;
    }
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
    wait_guest((int)pid, 0, 0, 0);
    return received == sizeof(error) ? error : -LINUX_EIO;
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
    fixed_native_fork_child(1);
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
    pid_t host = -1;
    char byte;
    if (!error) {
        sigset_t previous;
        host = fork_wait_child(current_thread->tid, &previous, 0);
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
    if (!error) error = watch_native_child(host, guest, 0);
    if (!error)
        error = (int)job_call((JobRequest){.operation = JOB_FORK, .target = host, .argument = guest}, -1, NULL);
    if (error) {
        close(ready[0]);
        if (host > 0) {
            while (waitpid(host, NULL, 0) < 0 && errno == EINTR) {}
            forget_wait_child(host);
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
        darwin_guest_unlock_for_wait();
        while (read(ready[0], &byte, sizeof(byte)) < 0 && errno == EINTR) {}
        darwin_guest_lock_after_wait();
    }
    close(ready[0]);
    return host;
}

void darwin_guest_on_exit(int status) {
    if (!process.instance) return;
    kernel_builtin_exit(&vfs);
    kernel_tmpfs_rights_exit(process.instance);
    KernelPidRecord self;
    if (!kernel_ptable_get(&shared_instance.processes, process.pid, &self) && self.core_wait) {
        struct rusage own, children;
        if (!getrusage(RUSAGE_SELF, &own) && !getrusage(RUSAGE_CHILDREN, &children))
            kernel_ptable_exit_usage(&shared_instance.processes, process.pid,
                usage_ns(own.ru_utime) + guest_native_usage(children.ru_utime, task.reaped_for_core_user_ns),
                usage_ns(own.ru_stime) + guest_native_usage(children.ru_stime, task.reaped_for_core_system_ns));
        return;
    }
    darwin_instance_shared_exited(&shared_instance, getpid(), (status & 255) << 8);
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
        if (!error) kernel_path_changed(&path);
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
    regions[task.memory->region_count++] = (GuestRegion){.start = {addr}, .size = size, .permissions = perms};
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
    if (dwho == RUSAGE_CHILDREN && task.in_instance) {
        KernelPidRecord self;
        if (!kernel_ptable_get(&shared_instance.processes, process.pid, &self)) {
            ru.ru_utime = usage_time(guest_native_usage(ru.ru_utime, task.reaped_for_core_user_ns)
                                       + self.children_user_ns);
            ru.ru_stime = usage_time(guest_native_usage(ru.ru_stime, task.reaped_for_core_system_ns)
                                       + self.children_system_ns);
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
    int fd = (int)(uint32_t)args[0];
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
        exec_host_block();
        pthread_mutex_unlock(task.lock);
        sched_yield();
        pthread_mutex_lock(task.lock);
        exec_host_unblock();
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
    case GUEST_GETPID: return process.host_user_namespaces ? kernel_getpid(kernel_task) : darwin_vfs_pid();
    case GUEST_GETTID: return current_thread ? kernel_gettid(&current_thread->task) : process.pid;
    case GUEST_GETPPID: {
        if (!task.in_instance) return getpid() == task.initial_pid ? 1 : getppid();
        KernelProcessTable *table = kernel_cred_table(&process);
        KernelPidRecord self;
        if (kernel_ptable_pidns_id(table, process.pid) ||
            (table && !kernel_ptable_get(table, process.pid, &self) && self.core_wait))
            return kernel_getppid(kernel_task);
        return job_call((JobRequest){.operation = JOB_GET_PARENT}, -1, NULL);
    }
    case GUEST_SETPGID: case GUEST_GETPGID: case GUEST_GETSID: case GUEST_SETSID: {
        if (!task.in_instance) return -38;
        enum GuestJobOperation operation = op == GUEST_SETPGID ? JOB_SET_GROUP :
            op == GUEST_GETPGID ? JOB_GET_GROUP : op == GUEST_GETSID ? JOB_GET_SESSION : JOB_SET_SESSION;
        if (kernel_ptable_pidns_id(kernel_cred_table(&process), process.pid))
            return kernel_job_control(kernel_task, operation, fd, (int32_t)args[1]);
        int64_t result = job_call((JobRequest){.operation = operation, .target = fd, .argument = (int32_t)args[1]}, -1, NULL);
        if (result >= 0 && process.host_user_namespaces &&
            (operation == JOB_SET_SESSION || operation == JOB_SET_GROUP))
            (void)kernel_job_control(kernel_task, operation, fd, (int32_t)args[1]);
        return result;
    }
    case GUEST_BRK: return (int64_t)task.brk;
    case GUEST_FORK: {
        if (darwin_checkpoint_memory_active()) return -LINUX_ENOTSUP;
        const uint64_t tid_flags = KERNEL_CLONE_PARENT_SETTID | KERNEL_CLONE_CHILD_SETTID | KERNEL_CLONE_CHILD_CLEARTID;
        const uint64_t sigchld = 17;
        const uint64_t vfork = KERNEL_CLONE_VFORK | sigchld;
        const uint64_t namespace_flags = KERNEL_CLONE_NEWUSER | KERNEL_CLONE_NEWPID;
        uint64_t flags = args[0] & ~KERNEL_CLONE_CLEAR_SIGHAND;
        const uint64_t fork_flags = tid_flags | namespace_flags | KERNEL_CSIGNAL | KERNEL_CLONE_PARENT;
        if (!(flags & ~fork_flags)) {
            if ((args[0] & namespace_flags) && !process.host_user_namespaces) return -LINUX_EINVAL;
            if (args[1] && ((args[1] & 15) || args[1] < 16 ||
                guest_memory_prefix(task.memory, (GuestAddress){args[1] - 16}, 16, GUEST_WRITE) != 16))
                return -LINUX_EFAULT;
            return fork_guest(kernel_task, args[0]);
        }
        if (flags != vfork && flags != (vfork | KERNEL_CLONE_VM)) return -LINUX_EINVAL;
        return fork_guest(kernel_task, args[0]);
    }
    case GUEST_EXECVE: return exec_guest(kernel_task, args, NULL);
    case GUEST_WAIT: return wait_guest(fd, args[1], (uint32_t)args[2], args[3]);
    case GUEST_WAITID: return waitid_guest(kernel_task, args);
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
    .native_memfd = 1,
};

const GuestSockets *darwin_guest_sockets(void) { return &sockets; }
