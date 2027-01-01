// The Linux host's signals (core/host.h: HostThread, HostProc) and signal-driven I/O (HostAsync)
// for the x86-64 worker (worker/linux_x86_64.c): the host's handlers post the guest's signals to
// the kernel, and the guest's dispositions route the host's. See signals.h.
#include "signals.h"
#include "broker.h"
#include "host/posix/kernel_thread.h"
#include "zygote.h"
#include "host/posix/errno_map.h"
#include "host/posix/host_net_offline.h"
#include "core/event/waiter.h"
#include "core/fd/fasync.h"
#include "core/instance/process_table.h"
#include "core/net/socket.h"
#include "core/task/sys_process.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"
#include "core/task/vfork.h"
#include "core/task/process_set.h"
#include "core/util/debug_options.h"
#include "spawn_limit.h"
#include "syscall_filter.h"
#include "../posix/host_file.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/futex.h>
#include <linux/membarrier.h>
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

enum { SIGNAL_COUNT = 64 };

static const LinuxSignalsHost *host;

void linux_signals_init(const LinuxSignalsHost *worker_host) { host = worker_host; }

void linux_signals_open(LinuxSignals *signals, KernelProcess *process, GuestFdTable *files) {
    *signals = (LinuxSignals){.process = process, .files = files, .watch_task = {.process = process}};
    pthread_mutex_init(&signals->watch_lock, NULL);
}

// ---- Signals (core/host.h) ----------------------------------------------------------------------

// The engine's own: faults in guest code, which it handles (host/linux/shadow_x86_64.c).
static int engine_signal(int signal) {
    if (signal == SIGSYS && debug_option("shadow-hybrid")) return 1;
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

// Who a host signal is for: the guest process the receiving thread runs in (LinuxSignals.process;
// with no guest thread, the host process's own) or that thread as one of its threads; or the
// process the receiving thread runs (one that thread caused itself).
typedef enum { FOR_PROCESS, FOR_THREAD, FOR_RUNNING } SignalFor;

// The guest's siginfo of host signal `signal` with `info`, and who it is for. Signals between the
// instance's processes go through the process table (kernel_process_signal), never as host
// signals: these are the host kernel's, or a process's outside the instance. Linux's siginfo, but
// for the sender's pid, a host pid, which is the guest's (0 for a process outside the instance).
// One the host sent this very host process as kill does is what a thread caused (SIGPIPE,
// SIGXFSZ), for the process it runs.
static LinuxSignalfdSiginfo guest_record(const siginfo_t *info, SignalFor *to) {
    LinuxSigInfo raw; // the host's siginfo_t is Linux's
    memcpy(&raw, info, sizeof(raw));
    LinuxSignalfdSiginfo record;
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
    LinuxGuestThread *thread = linux_thread_current();
    // Whatever the signal, the kernel's frame returns into the guest's code: the engine puts back
    // what the frame did not keep (LinuxEngine.signal_frame).
    if (thread && (*host->engine)->signal_frame) (*host->engine)->signal_frame(thread, context);
    // The reaper supplies the canonical status and guest identity. The host's
    // raw child signal can arrive after the guest PID has been reaped.
    if (signal == SIGCHLD && info->si_code > 0) return;
    int saved_errno = errno;
    if (signal == LINUX_KICK_SIGNAL && linux_thread_is_kick(thread, info)) {
        if (thread) {
            linux_thread_steer_host_call(context);
            (*host->engine)->interrupted(thread, context);
        }
        errno = saved_errno;
        return;
    }
    KernelTask *task = thread ? host->task(thread) : NULL;
    KernelProcess *process = (task ? host->signals(task->process) : host->own)->process;
    // The host's terminal signals its whole foreground group, every worker of the instance; the
    // relay posts it to the processes this one runs that are in the guest's foreground group.
    if (info->si_code == SI_KERNEL && terminal_signal(signal)) {
        if (host->set) kernel_process_set_terminal(host->set, process, *host->host_terminal, signal);
        else kernel_signal_from_terminal(process, *host->host_terminal, signal);
        errno = saved_errno;
        return;
    }
    SignalFor to;
    LinuxSignalfdSiginfo record = guest_record(info, &to);
    KernelProcess *running = task ? task->process : process;
    // Several guest processes: a SIGCONT from outside continues the job the caller's shell stopped
    // with this host process (fg; host/linux/broker.h, linux_broker_first_stopped), which is the
    // guest foreground group of the host's terminal, as the terminal's signals reach it.
    if (host->set && signal == SIGCONT && to != FOR_RUNNING && *host->host_terminal) {
        kernel_process_set_terminal(host->set, process, *host->host_terminal, signal);
        errno = saved_errno;
        return;
    }
    // Several guest processes: what came from outside the instance for the host process is the
    // root's, whichever thread the host gave it to.
    if (host->set && to != FOR_RUNNING && process != host->own->process) {
        kernel_signal_post(host->own->process, NULL, HOST_SIGNAL_PROCESS, &record);
        errno = saved_errno;
        return;
    }
    switch (to) {
    case FOR_PROCESS:
        // At the thread a vfork child runs on (core/task/vfork.h): the parent's, whose other threads
        // take it. This thread passes it on as it next delivers.
        kernel_signal_post(process, task, HOST_SIGNAL_PROCESS, &record);
        if (running != process) interrupt_task(task);
        break;
    case FOR_THREAD: // for the thread as this process's, which keeps it while it runs a vfork child
        kernel_signal_post(process, task, HOST_SIGNAL_THREAD, &record);
        break;
    case FOR_RUNNING: kernel_signal_post(running, task, HOST_SIGNAL_PROCESS, &record); break;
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
#if defined(__aarch64__)
__asm__(".pushsection .text\n"
        ".type worker_sigreturn, @function\n"
        "worker_sigreturn:\n"
        "    mov x8, #139\n"
        "    svc #0\n"
        ".popsection");
#else
__asm__(".pushsection .text\n"
        ".type worker_sigreturn, @function\n"
        "worker_sigreturn:\n"
        "    mov $15, %eax\n"
        "    syscall\n"
        ".popsection");
#endif

static void host_sigaction(int signal, const HostSigaction *update, HostSigaction *previous) {
    HostSigaction action;
    if (update) {
        action = *update;
        action.flags |= HOST_SA_RESTORER;
        action.restorer = worker_sigreturn;
    }
    syscall(SYS_rt_sigaction, signal, update ? &action : NULL, previous, sizeof(uint64_t));
}

#if defined(__x86_64__)
void linux_hybrid_signals_catch_asm(int signal, siginfo_t *info, void *context) __attribute__((visibility("hidden")));
#endif

static void route_signal(int signal, HostSignalRoute route) {
    // SIGKILL and SIGSTOP have no disposition; the engine's signals stay the engine's.
    if (signal == SIGKILL || signal == SIGSTOP || engine_signal(signal)) return;
    // No SA_RESTART: a host call it interrupts returns EINTR, and the kernel decides. Kicks are
    // caught whatever the guest does with its signal 64, which the kernel then drops.
    void *catch_fn = (void *)linux_signals_catch;
#if defined(__x86_64__)
    if (debug_option("shadow-hybrid")) catch_fn = (void *)linux_hybrid_signals_catch_asm;
#endif
    HostSigaction action = {.handler = catch_fn, .flags = SA_SIGINFO | SA_ONSTACK, .mask = ~UINT64_C(0)};
    // Nor SIGCHLD: ignored, the host would reap the worker's children itself (reap_host_children).
    // Nor where the host process runs several guest processes: one's disposition is not another's.
    if (route == HOST_SIGNAL_IGNORE && signal != LINUX_KICK_SIGNAL && signal != SIGCHLD && !host->set)
        action = (HostSigaction){.handler = SIG_IGN};
    host_sigaction(signal, &action, NULL);
}

// The host's default action, which is Linux's: the signal is raised on this thread with it. Never
// a stop: the kernel parks a stopped process itself (job_stopped). The guest's core dump is the
// kernel's to report (core/instance/process_table.h, kernel_ptable_exit): the host dumps none of the worker.
// A limit of 0 is not enough: a core_pattern that pipes to a program (systemd-coredump, apport) is
// started whatever RLIMIT_CORE says, and the worker does not end until that program lets go of it,
// which a busy host may take seconds to do (GitHub's ubuntu-24.04 runners pipe to systemd-coredump).
// A process that is not dumpable dumps to no core_pattern (do_coredump); it is not while it ends.
static void default_action(int signal) {
    static const struct rlimit no_core = {0, 0};
    syscall(SYS_prlimit64, 0, RLIMIT_CORE, &no_core, NULL);
    int dumpable = (int)syscall(SYS_prctl, PR_GET_DUMPABLE, 0, 0, 0, 0);
    syscall(SYS_prctl, PR_SET_DUMPABLE, 0, 0, 0, 0);
    HostSigaction action = {.handler = SIG_DFL}, previous;
    host_sigaction(signal, &action, &previous);
    uint64_t unblock = UINT64_C(1) << (signal - 1), mask;
    syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &unblock, &mask, sizeof(mask));
    // Through the worker's filter (linux_signal_self). Should nothing end the process, it ends as
    // a shell reports a death by this signal rather than run on as if never signalled.
    if (linux_signal_self(signal)) syscall(SYS_exit_group, 128 + signal);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, sizeof(mask));
    host_sigaction(signal, &previous, NULL);
    if (dumpable == 1) syscall(SYS_prctl, PR_SET_DUMPABLE, 1, 0, 0, 0);
}

// Ends the process as Linux does when execve fails after the old program is gone.
_Noreturn void linux_signals_die(int signal) {
    kernel_ptable_exit_begin(NULL);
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
static void interrupt_task(KernelTask *task) {
    kernel_task_interrupt(task);
    (*host->engine)->kick(host->thread(task));
}

// HostThread.host_call: through linux_thread_host_call, which a kick ends before the call sleeps
// as well as during it. A thread that runs no guest thread (the watch thread, the control thread)
// makes the call as it is.
//
// Only a kick (thread->interrupted, set before it is sent) ends the call for the kernel. Another host
// signal the thread happens to take is not the guest thread's: chiefly the host's own SIGCHLD when
// a guest child (a host child of this process) ends, which Linux gives the main thread before any
// other, and whose handler does nothing (linux_signals_catch). Such an EINTR is no reason to end a
// guest wait, which would then run again from the start and lose what it had done (a MSG_WAITALL
// receive that took some). The call goes on as with SA_RESTART; a futex wait, which is how the
// kernel's waits sleep (kernel_cond_wait_guest), reports a wakeup instead, so that its caller
// looks again and counts its time from its deadline.
static long host_call(KernelTask *task, long number, const uint64_t args[6]) {
    LinuxGuestThread *thread = linux_thread_current();
    if (thread && host->task(thread) == task) {
        for (;;) {
            long result = linux_thread_host_call(thread, number, args);
            if (result != -EINTR || atomic_load(&thread->interrupted)) return result;
            if (number == SYS_futex) return 0;
        }
    }
    long result = syscall(number, args[0], args[1], args[2], args[3], args[4], args[5]);
    return result < 0 ? -(long)errno : result;
}

// HostThread.interrupt_seen: the kick is answered, so that the thread's next host call sleeps
// (linux_host_call looks at thread->interrupted before it starts). A kick sent after this sets it
// again. The engines' own kicks are for threads that run guest code, not for one in a system call.
static void interrupt_seen(KernelTask *task) {
    LinuxGuestThread *thread = linux_thread_current();
    if (thread && host->task(thread) == task) atomic_store(&thread->interrupted, 0);
}

// HostThread.named: the calling thread takes the guest thread's name.
static void named(KernelTask *task, const char *name) {
    (void)task;
    prctl(PR_SET_NAME, name, 0, 0, 0);
}

// A host thread's CPU clock of `kind` (Linux's CPUCLOCK_PROF 0, VIRT 1, SCHED 2), as
// pthread_getcpuclockid makes its id from the thread's tid.
static uint64_t thread_clock_ns(pid_t tid, int kind, int *failed) {
    struct timespec time;
    if (clock_gettime((clockid_t)((~(clockid_t)tid) * 8 + 4 + kind), &time)) {
        *failed = 1;
        return 0;
    }
    return (uint64_t)time.tv_sec * 1000000000 + (uint64_t)time.tv_nsec;
}

// HostThread.cpu_time: the thread's clocks, which any thread of the host process can read. All it
// ran (SCHED) is exact; the kernel samples user and system time at its ticks, so the split is
// theirs, scaled to the total, as the kernel's own getrusage scales it (cputime_adjust).
static int cpu_time(KernelTask *task, uint64_t *user_ns, uint64_t *system_ns) {
    LinuxGuestThread *thread = host->thread(task);
    pid_t tid = thread ? (pid_t)thread->tid : 0;
    *user_ns = *system_ns = 0;
    if (tid <= 0) return 0; // not started yet
    int failed = 0;
    uint64_t total = thread_clock_ns(tid, 2, &failed), user = thread_clock_ns(tid, 1, &failed),
             both = thread_clock_ns(tid, 0, &failed);
    if (failed) return -LINUX_ESRCH; // gone
    uint64_t scaled = both ? (uint64_t)((unsigned __int128)total * user / both) : total;
    *user_ns = scaled;
    *system_ns = total - scaled;
    return 0;
}

// HostThread.barriers: what the host's own membarrier can do, asked once.
static unsigned barriers(KernelTask *task) {
    (void)task;
    static _Atomic unsigned known; // the answer, plus one
    unsigned answer = atomic_load_explicit(&known, memory_order_relaxed);
    if (!answer) {
        long commands = syscall(SYS_membarrier, MEMBARRIER_CMD_QUERY, 0, 0);
        answer = 1;
        if (commands > 0 && (commands & MEMBARRIER_CMD_PRIVATE_EXPEDITED)) answer += HOST_BARRIER_PROCESS;
        if (commands > 0 && (commands & MEMBARRIER_CMD_GLOBAL)) answer += HOST_BARRIER_INSTANCE;
        atomic_store_explicit(&known, answer, memory_order_relaxed);
    }
    return answer - 1;
}

// HostThread.barrier: the guest's threads are the host's. The host process registers when it first
// has to; a guest process that is not registered never comes here.
static int64_t barrier(KernelTask *task, unsigned whose) {
    (void)task;
    if (whose == HOST_BARRIER_INSTANCE) return syscall(SYS_membarrier, MEMBARRIER_CMD_GLOBAL, 0, 0) ? -errno : 0;
    if (!syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0)) return 0;
    if (errno != EPERM || syscall(SYS_membarrier, MEMBARRIER_CMD_REGISTER_PRIVATE_EXPEDITED, 0, 0)) return -errno;
    return syscall(SYS_membarrier, MEMBARRIER_CMD_PRIVATE_EXPEDITED, 0, 0) ? -errno : 0;
}

static const HostThread host_thread = {.wait_signal = wait_signal, .signal_posted = signal_posted,
                                       .interrupt = interrupt_task, .host_call = host_call,
                                       .interrupt_seen = interrupt_seen,
                                       .start = posix_kernel_thread_start, .named = named,
                                       .cpu_time = cpu_time, .barriers = barriers, .barrier = barrier};
// `process` stopped by `signal`, or continued (0), in the kernel (core/task/sys_signal.c, "Stops"):
// for guest pid 1, it tells the broker, which follows a stop of the terminal's (^Z) so that the
// caller's shell sees its job stop (host/linux/broker.h, linux_broker_first_stopped).
static void job_stopped(KernelProcess *process, int signal) {
    (void)signal;
    if (host->signals(process)->process->pid == 1) linux_broker_first_stopped();
}

void linux_signals_stop_host(void) {
    HostSigaction action = {.handler = SIG_DFL}, previous;
    host_sigaction(SIGTSTP, &action, &previous);
    // Raised at this thread, which alone takes it: the host stops the whole process before the
    // call returns, and goes on when it is continued.
    uint64_t unblock = UINT64_C(1) << (SIGTSTP - 1), mask;
    syscall(SYS_rt_sigprocmask, SIG_UNBLOCK, &unblock, &mask, sizeof(mask));
    linux_signal_self(SIGTSTP);
    syscall(SYS_rt_sigprocmask, SIG_SETMASK, &mask, NULL, sizeof(mask));
    host_sigaction(SIGTSTP, &previous, NULL);
}

static int end_alone(KernelProcess *process, int signal) {
    return host->set && host->end_alone ? host->end_alone(process, signal) : 0;
}

static const HostProc host_proc = {.route_signal = route_signal,
                                   .default_action = default_action,
                                   .end_alone = end_alone,
                                   .job_stopped = job_stopped,
                                   .start_exec = linux_zygote_exec};

// ---- Signal-driven I/O (core/fd/fasync.h) ---------------------------------------------------------
//
// The host kernel watches the files: a file with an owner or O_ASYNC is owned in the host by the
// guest process's watch thread (LinuxSignals; F_SETOWN_EX, F_OWNER_TID), which gets ASYNC_SIGNAL with the host
// descriptor and the band for each change while O_ASYNC is set (F_SETSIG), SIGIO when the host's
// queue of them overflowed, and SIGURG for out-of-band data on a socket. It blocks them all and
// takes them with sigwaitinfo, under the process's FD locks, and core sends the guest's signals.
// sigwaitinfo also takes one of those numbers that a process outside the instance sends this one:
// the watch thread posts it to a guest thread that does not block it. A fork child's thread starts as one of its files is watched; the files it
// inherited stay the parent's to watch until then.

enum { ASYNC_SIGNAL = 63 };

// The host descriptor of a host file or a socket; -1 for anything else.
static int async_host_fd(const GuestFdResource *resource) {
    int fd = host_file_fd(resource);
    if (fd < 0 && guest_socket_resource(*resource)) fd = posix_host_socket_fd(guest_socket_handle(*resource));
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
    LinuxSignals *signals = argument;
    KernelTask *task = &signals->watch_task;
    KernelProcess *process = signals->process;
    sigset_t wanted;
    sigemptyset(&wanted);
    sigaddset(&wanted, ASYNC_SIGNAL);
    sigaddset(&wanted, SIGIO);
    sigaddset(&wanted, SIGURG);
    sigaddset(&wanted, SIGCHLD);
    kernel_current = task;
    signals->watch_tid = gettid();
    sem_post(&signals->watch_started);
    for (;;) {
        siginfo_t info;
        int signal = take_watched_signal(&wanted, &info);
        if (atomic_load(&signals->closing)) break;
        if (signal < 0) continue;
        // The doorbell of the child-signal mailbox (a tgkill to this thread), or the host's own
        // SIGCHLD for a host child: neither is the guest's. The signal, if any, is in the table,
        // which core hands over once (kernel_signal_receive_children).
        if (signal == SIGCHLD && (info.si_code == SI_TKILL || info.si_code > 0)) {
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            host->receive_child_signals(signals);
            kernel_lock_release(task);
            continue;
        }
        // One sent to the process, which a thread in sigwaitinfo takes as well as one sent to it:
        // the guest's, posted to a thread that does not block it, as the host would have given it.
        if (info.si_code <= 0) {
            SignalFor to;
            LinuxSignalfdSiginfo record = guest_record(&info, &to);
            kernel_lock_acquire(task, KSYS_LOCK_SIGNAL);
            KernelTask *receiver = process->tasks;
            for (KernelTask *other = process->tasks; other; other = other->next_task)
                if (!(other->signal_mask & (UINT64_C(1) << (signal - 1)))) {
                    receiver = other;
                    break;
                }
            kernel_signal_post(process, receiver, HOST_SIGNAL_PROCESS, &record);
            kernel_lock_release(task);
            continue;
        }
        kernel_lock_acquire(task, KSYS_LOCK_FD);
        if (signal == ASYNC_SIGNAL) {
            int fd = info.si_fd;
            kernel_fasync_ready(task, signals->files, same_host_fd, &fd, info.si_code, info.si_band);
        } else if (signal == SIGURG) {
            kernel_fasync_urgent(task, signals->files, has_urgent_data, NULL);
        } else {
            kernel_fasync_overflow(task, signals->files);
        }
        kernel_lock_release(task);
    }
    kernel_current = NULL;
    sem_post(&signals->watch_ended);
    return NULL;
}

// The tid of the watch thread of `signals`, which it starts with every signal blocked; 0 when it
// cannot.
static pid_t async_thread(LinuxSignals *signals) {
    pthread_mutex_lock(&signals->watch_lock);
    if (!signals->watch_tid) {
        sigset_t all, previous;
        sigfillset(&all);
        pthread_sigmask(SIG_SETMASK, &all, &previous);
        pthread_t thread;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        sem_init(&signals->watch_started, 0, 0);
        sem_init(&signals->watch_ended, 0, 0);
        int error = pthread_create(&thread, &attributes, async_main, signals);
        if (error) linux_spawn_limit_report(error);
        else
            while (sem_wait(&signals->watch_started) && errno == EINTR) {}
        pthread_attr_destroy(&attributes);
        pthread_sigmask(SIG_SETMASK, &previous, NULL);
    }
    pid_t tid = signals->watch_tid;
    pthread_mutex_unlock(&signals->watch_lock);
    return tid;
}

int linux_signals_watch_children(KernelProcess *process) {
    pid_t receiver = async_thread(host->signals(process));
    if (!receiver) return -LINUX_EAGAIN;
    pid_t self = getpid();
    if (kernel_ptable_child_receiver(host->processes, process->pid, self, receiver))
        syscall(SYS_tgkill, self, receiver, SIGCHLD);
    return 0;
}

// HostAsync.watch: the watch thread of the guest process owns the host file, and gets its changes
// while `async`.
static int watch_async(KernelProcess *process, const GuestFdResource *resource, int async) {
    int fd = async_host_fd(resource);
    if (fd < 0) return -LINUX_ENOTSUP;
    pid_t tid = async_thread(host->signals(process));
    if (!tid) return -LINUX_EAGAIN;
    struct f_owner_ex owner = {.type = F_OWNER_TID, .pid = tid};
    int flags = fcntl(fd, F_GETFL);
    if (flags < 0 || fcntl(fd, F_SETOWN_EX, &owner) || fcntl(fd, F_SETSIG, ASYNC_SIGNAL)) return -errno;
    return fcntl(fd, F_SETFL, async ? flags | O_ASYNC : flags & ~O_ASYNC) ? -errno : 0;
}

static const HostAsync host_async = {.watch = watch_async};
static Host host_system = {.thread = &host_thread, .proc = &host_proc, .async = &host_async};

const Host *linux_host_system(const HostMem *mem, const HostTask *task, const GuestFdEventOps *events) {
    host_system.mem = mem;
    host_system.task = task;
    host_system.events = events;
    return &host_system;
}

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

void linux_signals_forked(LinuxSignals *signals) {
    signals->watch_tid = 0;
    pthread_mutex_init(&signals->watch_lock, NULL);
}

void linux_signals_close(LinuxSignals *signals) {
    pthread_mutex_lock(&signals->watch_lock);
    pid_t tid = signals->watch_tid;
    if (tid) {
        atomic_store(&signals->closing, 1);
        syscall(SYS_tgkill, getpid(), tid, SIGCHLD);
        while (sem_wait(&signals->watch_ended) && errno == EINTR) {}
        sem_destroy(&signals->watch_started);
        sem_destroy(&signals->watch_ended);
        signals->watch_tid = 0;
    }
    pthread_mutex_unlock(&signals->watch_lock);
    pthread_mutex_destroy(&signals->watch_lock);
}
