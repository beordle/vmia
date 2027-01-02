#include "host/linux/process_table.h"
#include "host/linux/host_process.h"
#include "host/linux/leak_check.h"
#include "host/linux/signals.h"
#include "host/linux/spawn_limit.h"
#include "host/posix/errno_map.h"
#include "host/posix/snapshot_session.h"
#include "core/event/kernel_lock.h"
#include "core/event/wake.h"
#include "core/fd/files.h"
#include "core/instance/instance.h"
#include "core/mm/mm.h"
#include "core/task/sys_signal.h"
#include "core/task/sys_task.h"
#include "core/task/task.h"

#include <errno.h>
#include <limits.h>
#include <linux/futex.h>
#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdio.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <unistd.h>

static void yield_host(void) { sched_yield(); }

// A wait sleeps on the counter in shared memory: a futex that other workers wake. A kick or a
// signal ends it as any blocking call (blocking_syscall).
static int wait_children(void *context, KernelTask *task, _Atomic uint32_t *events, uint32_t seen) {
    LinuxProcessHost *host = context;
    if (!task) { // a sleep signals do not end: a kick or a host signal only returns early
        kernel_block_begin(kernel_current);
        syscall(SYS_futex, (uint32_t *)events, FUTEX_WAIT, seen, NULL, NULL, 0);
        kernel_block_end(kernel_current);
        return 0;
    }
    const uint64_t args[6] = {(uintptr_t)events, FUTEX_WAIT, seen};
    return host->blocking_syscall(task, SYS_futex, args) == -LINUX_EINTR ? -LINUX_EINTR : 0;
}

// The table holds the signal (core/instance/process_table.h, notify). A SIGCHLD in the child
// mailbox wakes the recipient's watch thread with a host SIGCHLD, even when the guest and host
// parents are different.
static void notify_parent(void *context, const KernelPidNotice *notice) {
    LinuxProcessHost *host = context;
    KernelWake *wake = host && host->instance ? host->instance->wake : NULL;
    if (wake && notice->channel && notice->pid > 0 && kernel_wake_channel_notify(wake, notice->pid, notice->channel))
        return;
    if (notice->events) syscall(SYS_futex, (uint32_t *)notice->events, FUTEX_WAKE, INT_MAX, NULL, NULL, 0);
    if (notice->host > 0 && notice->child_receiver) {
        syscall(SYS_tgkill, notice->host, notice->child_receiver, SIGCHLD);
    } else if (wake) {
        if (notice->host > 0) kernel_wake_ring_host(wake, notice->host);
        if (notice->pid > 0) kernel_wake_ring_pid(wake, notice->pid);
    }
}

// Under the process's SIGNAL locks, which the watch thread holds as it hands the signal over: a
// wait that finds the mailbox empty because the watch thread took it returns once it is posted.
// The wait returns next, so the call holds them only to its end, as one that delivers a signal.
static void receive_children(void *context) {
    LinuxProcessHost *host = context;
    if (!host || !kernel_current) return;
    kernel_lock_acquire(kernel_current, KSYS_LOCK_SIGNAL);
    kernel_signal_receive_children(host->instance->processes, kernel_current->process, kernel_current);
}

// This worker's host children, reaped as they end, stop or continue: what the table learns from
// the host. A guest process ends in the table when its host process is gone (and with it its
// files and locks), with the host's wait status, which is the guest's.
static struct {
    pthread_mutex_t lock; // reaping
    pthread_cond_t forked;
    int running, forked_since;
} reaper = {.lock = PTHREAD_MUTEX_INITIALIZER, .forked = PTHREAD_COND_INITIALIZER};

static uint64_t time_ns(struct timeval time) {
    return (uint64_t)time.tv_sec * 1000000000 + (uint64_t)time.tv_usec * 1000;
}

static void reap_host_children(void *context) {
    LinuxProcessHost *host = context;
    if (!host) return; // the broker reaps its own children
    Instance *instance = host->instance;
    KernelProcessTable *table = instance->processes;
    pthread_mutex_lock(&reaper.lock);
    for (;;) {
        int status;
        struct rusage usage;
        pid_t pid = linux_reap_child(instance, &status, &usage);
        if (pid <= 0) break;
        if (WIFSTOPPED(status) || WIFCONTINUED(status))
            kernel_ptable_stopped(table, kernel_ptable_pid_of_host(table, pid),
                                  WIFSTOPPED(status) ? WSTOPSIG(status) : 0);
        else {
            if (host->ended) host->ended(instance, pid, status);
            kernel_instance_process_gone(instance, pid, status, time_ns(usage.ru_utime),
                                         time_ns(usage.ru_stime));
            kernel_instance_reap_end(instance, (int64_t)getpid());
        }
    }
    pthread_mutex_unlock(&reaper.lock);
}

// Waits for a host child to change, without reaping it, then reaps under the lock that a guest's
// wait also takes (KernelProcessTableHost.collect): neither misses what the other reaped.
static void *reaper_main(void *argument) {
    for (;;) {
        siginfo_t info;
        if (!waitid(P_ALL, 0, &info, WEXITED | WSTOPPED | WCONTINUED | WNOWAIT | __WALL)) {
            const LinuxProcessHost *host = argument;
            posix_snapshot_debug_hold_ends(host ? host->instance : NULL);
            reap_host_children(argument);
            continue;
        }
        if (errno == EINTR) continue;
        // No children: until the next fork.
        pthread_mutex_lock(&reaper.lock);
        while (!reaper.forked_since) pthread_cond_wait(&reaper.forked, &reaper.lock);
        reaper.forked_since = 0;
        pthread_mutex_unlock(&reaper.lock);
    }
    return NULL;
}

// fork in the host, with the worker's own output flushed first so that it is not written twice.
// The parent tells the open files (kernel_files_after_fork); the child does once it knows its
// guest pid (become_child_process).
static pid_t fork_host(KernelFiles *files, KernelTask *task) {
    fflush(NULL);
    pid_t pid = fork();
    if (pid < 0) linux_spawn_limit_report(errno);
    if (!pid) host_leak_forked(); // the calling thread is the child's only one
    // The forking thread's own files, when it has them, are what the child has (core/task/sys_task.h).
    if (pid > 0 && files) kernel_files_after_fork_with(files, task ? kernel_task_files(task) : NULL, 0);
    return pid;
}

// fork_host for guest process `pid`, with the reaper: in the parent, the table learns the child's
// host pid before the reaper can see it end, and the reaper watches it, started at the first
// child; it takes no signals. The child has no reaper until it forks in turn. The child starts
// with no signals pending for `task` (the zygote's: its first thread's), as on Linux, and keeps
// one sent to it as soon as the parent has its pid: the host's signals stay blocked until the
// child's queues are cleared (kernel_signal_on_fork), so such a signal reaches the child's after
// that. `files` are the open files the child inherits, which hear of the fork, or NULL.
static void start_reaper_locked(LinuxProcessHost *process_host) {
    reaper.forked_since = 1;
    pthread_cond_signal(&reaper.forked);
    if (!reaper.running) { // with every signal blocked, as the thread starts
        pthread_t thread;
        pthread_attr_t attributes;
        pthread_attr_init(&attributes);
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        reaper.running = !pthread_create(&thread, &attributes, reaper_main, process_host);
        pthread_attr_destroy(&attributes);
    }
}

void linux_reaper_watch(LinuxProcessHost *process_host) {
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_mutex_lock(&reaper.lock);
    start_reaper_locked(process_host);
    pthread_mutex_unlock(&reaper.lock);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
}

pid_t linux_process_fork(LinuxProcessHost *process_host, KernelFiles *files, KernelTask *task, int32_t pid,
                         uint64_t flags) {
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_mutex_lock(&reaper.lock);
    pid_t host = fork_host(files, task);
    int error = errno;
    if (!host) {
        process_host->instance->processes->lock_host = getpid();
        kernel_ptable_after_fork();
        pthread_mutex_init(&reaper.lock, NULL);
        pthread_cond_init(&reaper.forked, NULL);
        reaper.running = reaper.forked_since = 0;
        mm_forked(task->process->memory);
        kernel_signal_on_fork(task, flags);
    } else if (host > 0) {
        kernel_ptable_set_host(process_host->instance->processes, pid, host, 0);
        start_reaper_locked(process_host);
    }
    if (host) pthread_mutex_unlock(&reaper.lock);
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    errno = error;
    return host;
}

static void notify_lifecycle(void *context) {
    LinuxProcessHost *host = context;
    if (host && host->instance && host->instance->wake && host->instance->events)
        kernel_wake_notify(host->instance->wake, &host->instance->events->host_requests, GUEST_EVENT_IN);
}

const KernelProcessTableHost linux_process_table_host = {
    .child_signal_mailbox = 1, .yield = yield_host, .alive = linux_host_alive,
    .wait = wait_children,
    .collect = reap_host_children, .notify = notify_parent, .lifecycle = notify_lifecycle,
    .receive = receive_children};
