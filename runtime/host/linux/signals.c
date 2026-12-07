// The Linux host's signals (core/host.h: HostThread, HostProc) and signal-driven I/O (HostAsync)
// for the x86-64 worker (worker/linux_x86_64.c): the host's handlers post the guest's signals to
// the kernel, the guest's dispositions route the host's, and signals between workers carry the
// guest's siginfo (linux_signals_queue). See signals.h.
#include "signals.h"
#include "host/posix/kernel_thread.h"
#include "zygote.h"
#include "../../core/errno_map.h"
#include "core/fd/fasync.h"
#include "core/instance/process_table.h"
#include "core/net/socket.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"
#include "core/task/vfork.h"
#include "../posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <semaphore.h>
#include <signal.h>
#include <stdint.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

enum {
    SIGNAL_COUNT = 64,
    // Every signal a worker sends a worker (linux_signals_queue) carries the guest's own siginfo:
    // Linux's layout with the guest's pid and uid, fixed by its sender when it sends, as Linux's
    // is. The host queues a signal for another process only with a negative si_code, so it goes
    // as SI_QUEUE, and si_errno holds GUEST_SIGINFO_TAG in its upper half, the guest's code
    // (biased, for the negative ones) and whether it is for one thread. guest_record undoes it.
    // Job control's signals (SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT) go as
    // LINUX_KICK_SIGNAL, which every worker catches, with the guest's signal in GUEST_SIGINFO_JOB
    // (job_signals): a host SIGSTOP would stop the receiver wherever it is, its locks held
    // (core/task/sys_signal.c, "Stops"), and the host delivers the standard signals lowest first, a
    // SIGCONT before the stop sent ahead of it; one real-time signal keeps them in order.
    GUEST_SIGINFO_TAG = 0x4b43,
    // The same for a signal of a vfork child, which goes to the host thread it runs on
    // (HOST_SIGNAL_VFORK, and with GUEST_SIGINFO_THREAD HOST_SIGNAL_VFORK_THREAD): the child that
    // thread runs takes it (linux_signals_catch). Without the tag, GUEST_SIGINFO_THREAD is for the
    // thread as the host process's own.
    GUEST_SIGINFO_TAG_VFORK = 0x4b56,
    GUEST_SIGINFO_TAG_CHILD = 0x80, // siginfo's union describes a child even for a custom exit signal
    GUEST_SIGINFO_TAG_SHIFT = 16,
    GUEST_SIGINFO_CODE = 0xfff,
    GUEST_SIGINFO_BIAS = 0x800,
    GUEST_SIGINFO_THREAD = 0x1000,
    GUEST_SIGINFO_JOB_SHIFT = 13,
    GUEST_SIGINFO_JOB = 0x7 << GUEST_SIGINFO_JOB_SHIFT,
};

static const LinuxSignalsHost *host;
static KernelTask async_task;

void linux_signals_init(const LinuxSignalsHost *worker_host) {
    host = worker_host;
    async_task.process = host->process;
}

// ---- Signals (core/host.h) ----------------------------------------------------------------------

// The engine's own: faults in guest code, which it handles (host/linux/shadow_x86_64.c).
static int engine_signal(int signal) {
    return signal == SIGSEGV || signal == SIGBUS || signal == SIGILL || signal == SIGFPE || signal == SIGTRAP;
}

// Whether a siginfo of the host names its sender's pid: kill's, tkill's, sigqueue's and a child's.
static int names_sender(int code) {
    return code == SI_USER || code == SI_TKILL || code == SI_QUEUE;
}

// What a terminal sends its foreground group: the host's line discipline sends it to the host's,
// which holds every worker of the instance (core/task/sys_process.h, "Terminals").
static int terminal_signal(int signal) {
    return signal == SIGINT || signal == SIGQUIT || signal == SIGTSTP || signal == SIGWINCH;
}

// The signals that go as LINUX_KICK_SIGNAL, by their GUEST_SIGINFO_JOB value (0: none).
static const int job_signals[] = {0, SIGSTOP, SIGTSTP, SIGTTIN, SIGTTOU, SIGCONT};

static uint32_t job_signal_index(int signal) {
    for (uint32_t index = 1; index < sizeof(job_signals) / sizeof(job_signals[0]); ++index)
        if (job_signals[index] == signal) return index;
    return 0;
}

// Who a host signal is for: the host process's own (worker.process) or its receiving thread as one
// of its threads; the process the receiving thread runs (one that thread caused itself); or the
// vfork child that thread runs (core/task/vfork.h), or its one thread.
typedef enum { FOR_PROCESS, FOR_THREAD, FOR_RUNNING, FOR_VFORK, FOR_VFORK_THREAD } SignalFor;

// The guest's siginfo of host signal `signal` with `info`, and who it is for.
static LinuxSignalfdSiginfo guest_record(const siginfo_t *info, SignalFor *to) {
    LinuxSigInfo raw; // the host's siginfo_t is Linux's
    memcpy(&raw, info, sizeof(raw));
    LinuxSignalfdSiginfo record;
    uint32_t word = (uint32_t)raw.error, tag = word >> GUEST_SIGINFO_TAG_SHIFT;
    int child_event = (tag & GUEST_SIGINFO_TAG_CHILD) != 0;
    tag &= ~GUEST_SIGINFO_TAG_CHILD;
    if (raw.code == SI_QUEUE && (tag == GUEST_SIGINFO_TAG || tag == GUEST_SIGINFO_TAG_VFORK)) {
        // A worker's (linux_signals_queue): the guest's siginfo as its sender gave it.
        raw.code = (int32_t)(word & GUEST_SIGINFO_CODE) - GUEST_SIGINFO_BIAS;
        raw.error = 0;
        kernel_siginfo_decode(&raw, &record, child_event);
        uint32_t job = (word & GUEST_SIGINFO_JOB) >> GUEST_SIGINFO_JOB_SHIFT;
        if (job && job < sizeof(job_signals) / sizeof(job_signals[0])) record.ssi_signo = (uint32_t)job_signals[job];
        int thread = (word & GUEST_SIGINFO_THREAD) != 0;
        *to = tag == GUEST_SIGINFO_TAG_VFORK ? (thread ? FOR_VFORK_THREAD : FOR_VFORK) : thread ? FOR_THREAD : FOR_PROCESS;
        return record;
    }
    // The host kernel's, or a process's outside the instance: Linux's siginfo, but for the
    // sender's pid, a host pid, which is the guest's (0 for a process outside the instance). One
    // the host sent this very host process as kill does is what a thread caused (SIGPIPE, SIGXFSZ),
    // for the process it runs.
    kernel_siginfo_decode(&raw, &record, 0);
    if (names_sender(info->si_code))
        record.ssi_pid = (uint32_t)kernel_ptable_pid_of_host(host->processes, info->si_pid);
    *to = info->si_code == SI_TKILL ? FOR_THREAD
          : info->si_code == SI_USER && info->si_pid == getpid() ? FOR_RUNNING : FOR_PROCESS;
    return record;
}

static void interrupt_task(KernelTask *task);

// The host's handler for the signals the guest catches: posts them to the kernel, to the thread
// it was sent to (tkill, tgkill) or the process. Also the handler of kicks, which share the
// guest's signal 64 (LINUX_KICK_SIGNAL): it sends the kicked thread on toward its safe point.
void linux_signals_catch(int signal, siginfo_t *info, void *context) {
    // The reaper supplies the canonical status and guest identity. The host's
    // raw child signal can arrive after the guest PID has been reaped.
    if (signal == SIGCHLD && info->si_code > 0) return;
    int saved_errno = errno;
    LinuxGuestThread *thread = linux_thread_current();
    if (signal == LINUX_KICK_SIGNAL && linux_thread_is_kick(thread, info)) {
        if (thread) {
            linux_thread_steer_host_call(context);
            (*host->engine)->interrupted(thread, context);
        }
        errno = saved_errno;
        return;
    }
    KernelTask *task = thread ? host->task(thread) : NULL;
    SignalFor to;
    LinuxSignalfdSiginfo record = guest_record(info, &to);
    // The host's terminal signals its whole foreground group; the guest's foreground group alone
    // takes it: this process, and each vfork child that runs on one of its threads, whose thread
    // is sent it as the child's.
    if (info->si_code == SI_KERNEL && terminal_signal(signal)) {
        int64_t children[8];
        int count = kernel_ptable_foreground_vfork(host->processes, getpid(), *host->host_terminal, children, 8);
        for (int index = 0; index < count; ++index)
            linux_signals_queue(HOST_SIGNAL_VFORK, (pid_t)children[index], getpid(), &record);
        if (!kernel_terminal_signal_reaches(host->process, *host->host_terminal)) {
            errno = saved_errno;
            return;
        }
    }
    KernelProcess *running = task ? task->process : host->process;
    switch (to) {
    case FOR_PROCESS:
        // At the thread a vfork child runs on (core/task/vfork.h): the parent's, whose other threads
        // take it. This thread passes it on as it next delivers.
        kernel_signal_post(host->process, task, HOST_SIGNAL_PROCESS, &record);
        if (running != host->process) interrupt_task(task);
        break;
    case FOR_THREAD: // for the thread as this process's, which keeps it while it runs a vfork child
        kernel_signal_post(host->process, task, HOST_SIGNAL_THREAD, &record);
        break;
    case FOR_RUNNING: kernel_signal_post(running, task, HOST_SIGNAL_PROCESS, &record); break;
    case FOR_VFORK:
    case FOR_VFORK_THREAD:
        // For the vfork child this thread runs; gone with the child once the thread is back.
        if (running != host->process)
            kernel_signal_post(running, task, to == FOR_VFORK ? HOST_SIGNAL_PROCESS : HOST_SIGNAL_THREAD, &record);
        break;
    }
    errno = saved_errno;
}

// The kernel's struct sigaction and rt_sigaction itself, without the C library, which keeps a few
// real-time signals for itself (glibc: 32 and 33) and refuses them. The guest's C library uses
// them (pthread_cancel); the worker uses none of them.
typedef struct {
    void *handler;
    unsigned long flags;
    void (*restorer)(void);
    uint64_t mask;
} HostSigaction;

enum { HOST_SA_RESTORER = 0x04000000 };

// Where a host signal handler returns to: rt_sigreturn.
void worker_sigreturn(void) __attribute__((visibility("hidden")));
__asm__(".pushsection .text\n"
        ".type worker_sigreturn, @function\n"
        "worker_sigreturn:\n"
        "    mov $15, %eax\n"
        "    syscall\n"
        ".popsection");

static void host_sigaction(int signal, const HostSigaction *update, HostSigaction *previous) {
    HostSigaction action;
    if (update) {
        action = *update;
        action.flags |= HOST_SA_RESTORER;
        action.restorer = worker_sigreturn;
    }
    syscall(SYS_rt_sigaction, signal, update ? &action : NULL, previous, sizeof(uint64_t));
}

static void route_signal(int signal, HostSignalRoute route) {
    // SIGKILL and SIGSTOP have no disposition; the engine's signals stay the engine's.
    if (signal == SIGKILL || signal == SIGSTOP || engine_signal(signal)) return;
    // No SA_RESTART: a host call it interrupts returns EINTR, and the kernel decides. Kicks are
    // caught whatever the guest does with its signal 64, which the kernel then drops.
    HostSigaction action = {.handler = (void *)linux_signals_catch, .flags = SA_SIGINFO | SA_ONSTACK, .mask = ~UINT64_C(0)};
    // Nor SIGCHLD: ignored, the host would reap the worker's children itself (reap_host_children).
    if (route == HOST_SIGNAL_IGNORE && signal != LINUX_KICK_SIGNAL && signal != SIGCHLD)
        action = (HostSigaction){.handler = SIG_IGN};
    host_sigaction(signal, &action, NULL);
}

// The host's default action, which is Linux's: the signal is raised on this thread with it. Never
// a stop: the kernel parks a stopped process itself (job_stopped). The guest's core dump is the
// kernel's to report (core/instance/process_table.h, kernel_ptable_exit): the host dumps none of the worker.
static void default_action(int signal) {
    static const struct rlimit no_core = {0, 0};
    syscall(SYS_prlimit64, 0, RLIMIT_CORE, &no_core, NULL);
    HostSigaction action = {.handler = SIG_DFL}, previous;
    host_sigaction(signal, &action, &previous);
    uint64_t unblock = UINT64_C(1) << (signal - 1), mask;
    syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &unblock, &mask, sizeof(mask));
    syscall(SYS_tgkill, getpid(), gettid(), signal);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, sizeof(mask));
    host_sigaction(signal, &previous, NULL);
}

// Ends the process as Linux does when execve fails after the old program is gone.
_Noreturn void linux_signals_die(int signal) {
    default_action(signal);
    _exit(128 + signal);
}

static int64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int wait_signal(KernelProcess *process, uint32_t seen, int64_t *timeout_ns) {
    int64_t start = timeout_ns ? monotonic_ns() : 0;
    struct timespec timeout = {0};
    if (timeout_ns && *timeout_ns > 0)
        timeout = (struct timespec){.tv_sec = *timeout_ns / 1000000000, .tv_nsec = *timeout_ns % 1000000000};
    kernel_block_begin_current();
    long result = syscall(SYS_futex, (uint32_t *)&process->signal_events, FUTEX_WAIT_PRIVATE, seen,
                          timeout_ns ? &timeout : NULL, NULL, 0);
    int error = errno;
    kernel_block_end_current();
    if (timeout_ns) *timeout_ns -= monotonic_ns() - start;
    return result < 0 && error == ETIMEDOUT ? -LINUX_ETIMEDOUT : 0;
}

static void signal_posted(KernelProcess *process) {
    syscall(SYS_futex, (uint32_t *)&process->signal_events, FUTEX_WAKE_PRIVATE, INT_MAX, NULL, NULL, 0);
}

// Kicks a thread of the process (HostThread.interrupt). The engine is chosen before any guest
// thread is listed or a signal is posted for one.
static void interrupt_task(KernelTask *task) { (*host->engine)->kick(host->thread(task)); }

// HostThread.host_call: through linux_thread_host_call, which a kick ends before the call sleeps
// as well as during it. A thread that runs no guest thread (the watch thread, the control thread)
// makes the call as it is.
static long host_call(KernelTask *task, long number, const uint64_t args[6]) {
    LinuxGuestThread *thread = linux_thread_current();
    if (thread && host->task(thread) == task) return linux_thread_host_call(thread, number, args);
    long result = syscall(number, args[0], args[1], args[2], args[3], args[4], args[5]);
    return result < 0 ? -(long)errno : result;
}

// HostThread.named: the calling thread takes the guest thread's name.
static void named(KernelTask *task, const char *name) {
    (void)task;
    prctl(PR_SET_NAME, name, 0, 0, 0);
}

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = interrupt_task, .host_call = host_call,
                                       .start = posix_kernel_thread_start, .named = named};
// Queues the guest's signal `info` for host process `target`, or for its thread `target` of
// process `group` (GUEST_SIGINFO_TAG). Every guest signal one worker sends a worker goes this way.
long linux_signals_queue(HostSignalTarget kind, pid_t target, pid_t group, const LinuxSignalfdSiginfo *info) {
    LinuxSigInfo queued;
    kernel_siginfo_encode(info, &queued);
    queued.code = SI_QUEUE;
    int vfork = kind == HOST_SIGNAL_VFORK || kind == HOST_SIGNAL_VFORK_THREAD;
    int thread = kind == HOST_SIGNAL_THREAD || kind == HOST_SIGNAL_VFORK_THREAD;
    uint32_t tag = vfork ? GUEST_SIGINFO_TAG_VFORK : GUEST_SIGINFO_TAG;
    if (info->child_event) tag |= GUEST_SIGINFO_TAG_CHILD;
    queued.error = (int32_t)(tag << GUEST_SIGINFO_TAG_SHIFT | ((uint32_t)(info->ssi_code + GUEST_SIGINFO_BIAS) & GUEST_SIGINFO_CODE) |
                             (thread ? GUEST_SIGINFO_THREAD : 0));
    int signal = (int)info->ssi_signo;
    uint32_t job = job_signal_index(signal);
    if (job) {
        queued.error |= (int32_t)(job << GUEST_SIGINFO_JOB_SHIFT);
        queued.signo = signal = LINUX_KICK_SIGNAL;
    }
    if (kind == HOST_SIGNAL_PROCESS) return syscall(SYS_rt_sigqueueinfo, target, signal, &queued);
    return syscall(SYS_rt_tgsigqueueinfo, group ? group : getpid(), target, signal, &queued);
}

// The host's side of kill, tkill, tgkill, rt_sigqueueinfo and rt_tgsigqueueinfo: the guest's
// siginfo, with the sender's guest pid and uid, to the receiver's host identity; its dispositions
// route the signal (route_signal), this process's included.
static int64_t send_signal(KernelTask *sender, HostSignalTarget kind, int32_t target, int32_t group,
                           const LinuxSignalfdSiginfo *info) {
    (void)sender;
    long result = linux_signals_queue(kind, target, group, info);
    return result < 0 ? -(int64_t)errno : result;
}

// The process stopped by `signal`, or continued (0), in the kernel (core/task/sys_signal.c, "Stops"):
// guest pid 1's tells the broker, its host parent, which follows a stop of the terminal's (^Z) so
// that the caller's shell sees its job stop (host/linux/broker.c, follow_first).
static void job_stopped(int signal) {
    (void)signal;
    if (host->process->pid == 1) kill(getppid(), SIGCHLD);
}

static const HostProc host_proc = {.route_signal = route_signal,
                                   .default_action = default_action,
                                   .send_signal = send_signal,
                                   .job_stopped = job_stopped,
                                   .start_exec = linux_zygote_exec};

// ---- Signal-driven I/O (core/fd/fasync.h) ---------------------------------------------------------
//
// The host kernel watches the files: a file with an owner or O_ASYNC is owned in the host by the
// worker's watch thread (F_SETOWN_EX, F_OWNER_TID), which gets ASYNC_SIGNAL with the host
// descriptor and the band for each change while O_ASYNC is set (F_SETSIG), SIGIO when the host's
// queue of them overflowed, and SIGURG for out-of-band data on a socket. It blocks them all and
// takes them with sigwaitinfo, under the process's FD locks, and core sends the guest's signals.
// sigwaitinfo also takes one of those numbers sent to the process (a guest's kill, or core's own
// signal-driven I/O, which send_signal queues): the watch thread posts it to a guest thread that
// does not block it. A fork child's thread starts as one of its files is watched; the files it
// inherited stay the parent's to watch until then.

enum { ASYNC_SIGNAL = 63 };

static struct {
    pthread_mutex_t lock;
    pid_t tid; // the watch thread's host tid, 0 before it starts
    sem_t started;
} async_watch = {.lock = PTHREAD_MUTEX_INITIALIZER};

// The watch thread's task: not one of the process's threads, but it holds the FD locks as one.

// The host descriptor of a host file or a socket; -1 for anything else.
static int async_host_fd(const GuestFdResource *resource) {
    int fd = host_file_fd(resource);
    if (fd < 0 && guest_socket_resource(*resource)) fd = (int)guest_socket_handle(*resource);
    return fd;
}

static int same_host_fd(const GuestFdResource *resource, void *context) {
    return async_host_fd(resource) == *(const int *)context;
}

// A socket the host's SIGURG was for: one whose urgent pointer arrived. The host sends SIGURG as
// it reads the pointer (tcp_check_urg), before it marks the byte as there; poll reports POLLPRI
// only once it is, and without the socket's lock, so a watch thread that looks at once could miss
// it. A peek at the out-of-band byte takes the socket's lock, so it sees the segment whole: the
// byte (1), or EAGAIN for a pointer whose byte is still to come. With SO_OOBINLINE the byte is in
// the stream, and only POLLPRI tells.
static int has_urgent_data(const GuestFdResource *resource, void *context) {
    (void)context;
    int fd = async_host_fd(resource);
    if (!guest_socket_resource(*resource) || fd < 0) return 0;
    char byte;
    if (recv(fd, &byte, 1, MSG_OOB | MSG_PEEK | MSG_DONTWAIT) == 1 || errno == EAGAIN) return 1;
    struct pollfd urgent = {.fd = fd, .events = POLLPRI};
    return poll(&urgent, 1, 0) == 1 && (urgent.revents & POLLPRI);
}

// sigwaitinfo, as the kernel reports it: the C library's (glibc's) reports a tgkill's SI_TKILL as
// SI_USER, which would make the mailbox's doorbell (notify_parent) read as a kill(2) of SIGCHLD from
// this very process, a signal for the guest.
static int take_watched_signal(const sigset_t *wanted, siginfo_t *info) {
    return (int)syscall(SYS_rt_sigtimedwait, wanted, info, NULL, sizeof(uint64_t));
}

static void *async_main(void *argument) {
    (void)argument;
    sigset_t wanted;
    sigemptyset(&wanted);
    sigaddset(&wanted, ASYNC_SIGNAL);
    sigaddset(&wanted, SIGIO);
    sigaddset(&wanted, SIGURG);
    sigaddset(&wanted, SIGCHLD);
    kernel_current = &async_task;
    async_watch.tid = gettid();
    sem_post(&async_watch.started);
    for (;;) {
        siginfo_t info;
        int signal = take_watched_signal(&wanted, &info);
        if (signal < 0) continue;
        // The doorbell of the child-signal mailbox (a tgkill to this thread), or the host's own
        // SIGCHLD for a host child: neither is the guest's. The signal, if any, is in the table,
        // which core hands over once (kernel_signal_receive_children).
        if (signal == SIGCHLD && (info.si_code == SI_TKILL || info.si_code > 0)) {
            kernel_lock_acquire(&async_task, KSYS_LOCK_SIGNAL);
            host->receive_child_signals();
            kernel_lock_release(&async_task);
            continue;
        }
        // One sent to the process, which a thread in sigwaitinfo takes as well as one sent to it:
        // the guest's, posted to a thread that does not block it, as the host would have given it.
        if (info.si_code <= 0) {
            SignalFor to;
            LinuxSignalfdSiginfo record = guest_record(&info, &to);
            kernel_lock_acquire(&async_task, KSYS_LOCK_SIGNAL);
            KernelTask *receiver = host->process->tasks;
            for (KernelTask *task = host->process->tasks; task; task = task->next_task)
                if (!(task->signal_mask & (UINT64_C(1) << (signal - 1)))) {
                    receiver = task;
                    break;
                }
            kernel_signal_post(host->process, receiver, HOST_SIGNAL_PROCESS, &record);
            kernel_lock_release(&async_task);
            continue;
        }
        kernel_lock_acquire(&async_task, KSYS_LOCK_FD);
        if (signal == ASYNC_SIGNAL) {
            int fd = info.si_fd;
            kernel_fasync_ready(&async_task, host->files, same_host_fd, &fd, info.si_code, info.si_band);
        } else if (signal == SIGURG) {
            kernel_fasync_urgent(&async_task, host->files, has_urgent_data, NULL);
        } else {
            kernel_fasync_overflow(&async_task, host->files);
        }
        kernel_lock_release(&async_task);
    }
    return NULL;
}

// The watch thread's tid, which it starts with every signal blocked; 0 when it cannot.
static pid_t async_thread(void) {
    pthread_mutex_lock(&async_watch.lock);
    if (!async_watch.tid) {
        sigset_t all, previous;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &previous);
        pthread_t thread;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        sem_init(&async_watch.started, 0, 0);
        if (!pthread_create(&thread, &attributes, async_main, NULL))
            while (sem_wait(&async_watch.started) && errno == EINTR) {}
        pthread_attr_destroy(&attributes);
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
    }
    pid_t tid = async_watch.tid;
    pthread_mutex_unlock(&async_watch.lock);
    return tid;
}

int linux_signals_watch_children(KernelProcess *process) {
    pid_t receiver = async_thread();
    if (!receiver) return -LINUX_EAGAIN;
    pid_t self = getpid();
    if (kernel_ptable_child_receiver(host->processes, process->pid, self, receiver))
        syscall(SYS_tgkill, self, receiver, SIGCHLD);
    return 0;
}

// HostAsync.watch: the watch thread owns the host file, and gets its changes while `async`.
static int watch_async(const GuestFdResource *resource, int async) {
    int fd = async_host_fd(resource);
    if (fd < 0) return -LINUX_ENOTSUP;
    pid_t tid = async_thread();
    if (!tid) return -LINUX_EAGAIN;
    struct f_owner_ex owner = {.type = F_OWNER_TID, .pid = tid};
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETOWN_EX, &owner) || fcntl(fd, F_SETSIG, ASYNC_SIGNAL)) return -errno;
    return fcntl(fd, F_SETFL, async ? flags | O_ASYNC : flags & ~O_ASYNC) ? -errno : 0;
}

static const HostAsync host_async = {.watch = watch_async};
const Host linux_host_system = {.thread = &host_thread, .proc = &host_proc, .async = &host_async};

// The guest starts with the host's ignored signals ignored, as a program execve starts does, and
// the host with the guest's dispositions.
void linux_signals_inherit(KernelProcess *process) {
    for (int signal = 1; signal <= SIGNAL_COUNT; ++signal) {
        HostSigaction action = {0};
        if (signal == SIGKILL || signal == SIGSTOP || engine_signal(signal)) continue;
        host_sigaction(signal, NULL, &action);
        if (action.handler == SIG_IGN) process->actions[signal - 1].handler = KERNEL_SIG_IGN;
    }
    kernel_process_sigchld_changed(process);
    kernel_signal_route_all(process);
}

void linux_signals_forked(void) {
    async_watch.tid = 0;
    pthread_mutex_init(&async_watch.lock, NULL);
}
