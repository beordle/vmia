// The host processes of a Linux instance (host_process.h): liveness, parents, reaping, keepers.

#include "host_process.h"
#include "broker.h"
#include "core/task/sys_process.h"

#include <errno.h>
#include <linux/futex.h>
#include <stdatomic.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <sched.h>
#include <semaphore.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#ifndef SYS_pidfd_open
#define SYS_pidfd_open 434
#endif
#ifndef SYS_close_range
#define SYS_close_range 436
#endif

enum {
    KEEPER_STACK_BYTES = 256 << 10,
    SPAWNER_STACK_BYTES = 64 << 10,
    DESCRIPTORS_WITHOUT_CLOSE_RANGE = 4096, // closed one by one on kernels before 5.9
};

// ---- Host processes -----------------------------------------------------------------------------

// The state, parent, thread count and optional host-reaped child CPU ticks from /proc/PID/stat.
static int read_stat(pid_t pid, char *state, pid_t *parent, long *num_threads, long long children[2]) {
    if (linux_broker_is_caged()) return -1;
    char path[64], text[512];
    snprintf(path, sizeof(path), "/proc/%d/stat", (int)pid);
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    ssize_t size = read(fd, text, sizeof(text) - 1);
    close(fd);
    if (size <= 0) return -1;
    text[size] = 0;
    // "PID (COMM) STATE PPID ...": the name may hold anything, so the fields after it are found
    // from its last parenthesis.
    char *end = strrchr(text, ')');
    int ppid;
    long threads = 1;
    if (!end) return -1;
    if (children) {
        // Fields 16..17 (cutime, cstime) and field 20 (num_threads), after state, ppid, and fields 5..15.
        if (sscanf(end + 1, " %c %d %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %lld %lld %*s %*s %ld",
                   state, &ppid, &children[0], &children[1], &threads) < 4) return -1;
    } else {
        // Field 20 (num_threads), after state (3), ppid (4), and fields 5..19 (15 fields).
        int n = sscanf(end + 1, " %c %d %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %*s %ld",
                       state, &ppid, &threads);
        if (n < 2) return -1;
    }
    *parent = (pid_t)ppid;
    if (num_threads) *num_threads = threads;
    return 0;
}

// Whether host process `pid` has not ended. A zombie has ended: the process table's lock taken over
// from a holder that is gone (core/instance/process_table.c, holder_gone) waits on this, and the
// zombie's reaper may be the one that waits, which reaps nothing until it has the lock. A pidfd
// tells an ended process from a running one without /proc, which a caged worker cannot open: it
// polls readable once the process has ended, reaped or not (Linux 5.3); kill(2) cannot, as it
// reaches a zombie.
static int host_pidfd_open(pid_t pid) {
#ifdef __ANDROID__
    // Android's untrusted_app seccomp filter kills processes with SIGSYS on SYS_pidfd_open (434).
    (void)pid;
    errno = ENOSYS;
    return -1;
#else
    return (int)syscall(SYS_pidfd_open, pid, 0);
#endif
}

static int pidfd_alive(pid_t pid) {
    int fd = host_pidfd_open(pid);
    if (fd < 0) return errno == ESRCH ? 0 : -1;
    struct pollfd ended = {.fd = fd, .events = POLLIN};
    int ready = poll(&ended, 1, 0);
    close(fd);
    return ready < 0 ? -1 : !(ready > 0 && (ended.revents & POLLIN));
}

int linux_host_alive(void *context, int64_t pid) {
    (void)context;
    if (pid <= 0) return 0;
    int alive = pidfd_alive((pid_t)pid);
    if (alive >= 0) return alive;
    if (kill((pid_t)pid, 0) && errno != EPERM) return 0;
    char state;
    pid_t parent;
    long num_threads = 1;
    // Without /proc, what kill says. When the thread-group leader exited via SYS_exit
    // (e.g. pthread_exit() in Darwin dispatch_main() daemons), /proc/PID/stat reports
    // state == 'Z' while live worker threads remain in the group (num_threads > 1); the
    // host process has not ended until every thread in the group has exited.
    return read_stat((pid_t)pid, &state, &parent, &num_threads, NULL) ||
           (state != 'Z' && state != 'X') || num_threads > 1;
}

pid_t linux_host_parent(pid_t pid) {
    char state;
    pid_t parent;
    return read_stat(pid, &state, &parent, NULL, NULL) ? -1 : parent;
}

// ---- Reaping ------------------------------------------------------------------------------------

static struct timeval without_host_children(struct timeval usage, long long child_ticks, long ticks_per_sec) {
    if (child_ticks <= 0 || ticks_per_sec <= 0) return usage;
    int64_t us = (int64_t)usage.tv_sec * 1000000 + usage.tv_usec;
    int64_t children_us = child_ticks / ticks_per_sec * 1000000 + child_ticks % ticks_per_sec * 1000000 / ticks_per_sec;
    int64_t self_us = us > children_us ? us - children_us : 0;
    return (struct timeval){.tv_sec = self_us / 1000000, .tv_usec = self_us % 1000000};
}

pid_t linux_reap_child(Instance *instance, int *status, struct rusage *usage) {
    for (;;) {
        // A look first, which leaves the child as it is: one that ended keeps its pid, and its
        // keeper the memory it walks, until the keeper is done.
        siginfo_t info;
        memset(&info, 0, sizeof(info));
        int wait_rc = waitid(P_ALL, 0, &info, WEXITED | WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT | __WALL);
        if (wait_rc < 0 && errno == EINVAL)
            wait_rc = waitid(P_ALL, 0, &info, WEXITED | WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT);
        if (wait_rc || !info.si_pid)
            return 0;
        long long children[2] = {0};
        int have_children_ticks = 0;
        if (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED) {
            kernel_instance_process_ending(instance, info.si_pid);
            char state;
            pid_t parent;
            have_children_ticks = !read_stat(info.si_pid, &state, &parent, NULL, children);
            // Once reaped, no one else sees it end: should this process be killed before it reports
            // the end, the report of its own finishes it (kernel_instance_reap_begin).
            int code = info.si_code == CLD_EXITED ? (info.si_status & 0xff) << 8
                                                  : (info.si_status & 0x7f) | (info.si_code == CLD_DUMPED ? 0x80 : 0);
            kernel_instance_reap_begin(instance, (int64_t)getpid(), info.si_pid, code);
        }
        pid_t pid = wait4(info.si_pid, status, WNOHANG | WUNTRACED | WCONTINUED | __WALL, usage);
        if (pid <= 0) continue;
        if (have_children_ticks && (children[0] || children[1])) {
            // wait4 includes everything reaped on the host. Core adds only guest-consumed descendants.
            long ticks_per_sec = sysconf(_SC_CLK_TCK);
            usage->ru_utime = without_host_children(usage->ru_utime, children[0], ticks_per_sec);
            usage->ru_stime = without_host_children(usage->ru_stime, children[1], ticks_per_sec);
        }
        return pid;
    }
}

// ---- The keeper ---------------------------------------------------------------------------------

// What the keeper needs, in the memory it shares with the worker. One per host process, whatever
// guest processes it runs: the instance knows a keeper by the host pid it keeps (KernelKeepers),
// and the walk takes the robust lists of every guest process of that host pid
// (kernel_process_robust_gone). `process` is the one that started it, through which it reaches
// the instance.
static struct {
    KernelProcess *process;
    pid_t worker;
    int pidfd;  // the worker's
    sem_t started;
    // Set by the keeper once it has closed the descriptors it was made with, copies of the
    // worker's: until then it holds their open files (an open file description lock, a pipe's
    // end), so the worker does not go on before (spawn_keeper).
    _Atomic uint32_t closed;
} keeper;

static void close_all_but(int kept) {
#ifndef __ANDROID__
    if ((!kept || !syscall(SYS_close_range, 0, kept - 1, 0)) && !syscall(SYS_close_range, kept + 1, ~0U, 0)) return;
#endif
    for (int fd = 0; fd < DESCRIPTORS_WITHOUT_CLOSE_RANGE; ++fd)
        if (fd != kept) close(fd);
}

// The keeper itself: a host process of its own, in the worker's address space.
static int keeper_main(void *argument) {
    (void)argument;
    close_all_but(keeper.pidfd);
    atomic_store(&keeper.closed, 1);
    syscall(SYS_futex, &keeper.closed, FUTEX_WAKE, 1, NULL, NULL, 0);
    prctl(PR_SET_NAME, "vmia-keeper", 0, 0, 0);
    // The worker's pidfd reads as ready once its last thread is gone. Every signal is blocked, so
    // nothing interrupts the wait. The system call itself: the C library's would take part in the
    // lending thread's cancellation state.
    struct pollfd worker = {.fd = keeper.pidfd, .events = POLLIN};
    while (syscall(SYS_ppoll, &worker, 1, NULL, NULL, 0) < 0 && errno == EINTR) {}
    kernel_process_robust_gone(keeper.process, keeper.worker, (int64_t)syscall(SYS_getpid));
    // Nothing of the worker's C library runs here: no atexit handler, no stdio flush.
    _exit(0);
}

void linux_keeper_forked(void) {
    keeper.worker = 0;
}

// The thread that makes the keeper and lends it its thread-local storage, which therefore must
// stay: it never ends.
static void *spawn_keeper(void *argument) {
    (void)argument;
    void *stack = mmap(NULL, KEEPER_STACK_BYTES, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_STACK, -1, 0);
    // No exit signal: a keeper that ends before the worker tells it nothing (its reaper finds it
    // all the same), and the broker that adopts it gets SIGCHLD, as for any orphan.
    atomic_store(&keeper.closed, 0);
    pid_t pid = stack == MAP_FAILED ? -1 : clone(keeper_main, (char *)stack + KEEPER_STACK_BYTES, CLONE_VM, NULL);
    struct timespec check = {.tv_nsec = 100 * 1000 * 1000}; // a keeper killed meanwhile never sets it
    while (pid > 0 && !atomic_load(&keeper.closed) && linux_host_alive(NULL, pid))
        syscall(SYS_futex, &keeper.closed, FUTEX_WAIT, 0, &check, NULL, 0);
    close(keeper.pidfd);
    if (pid > 0 && kernel_instance_keep(keeper.process->instance, keeper.worker, pid)) {
        // No room to say who keeps the worker: the keeper would walk unawaited. It goes.
        kill(pid, SIGKILL);
    }
    if (pid < 0 && stack != MAP_FAILED) munmap(stack, KEEPER_STACK_BYTES);
    sem_post(&keeper.started);
    for (;;) pause(); // every signal is blocked
    return NULL;
}

void linux_keeper_start(KernelProcess *process) {
    if (keeper.worker) return;
    keeper.process = process;
    keeper.worker = getpid();
    keeper.pidfd = host_pidfd_open(keeper.worker);
    if (keeper.pidfd < 0 || !process->instance || !process->instance->keepers) {
        if (keeper.pidfd >= 0) close(keeper.pidfd);
        return;
    }
    sem_init(&keeper.started, 0, 0);
    sigset_t all, previous;
    sigfillset(&all);
    pthread_sigmask(SIG_SETMASK, &all, &previous);
    pthread_attr_t attributes;
    pthread_t thread;
    int error = pthread_attr_init(&attributes);
    if (!error) {
        pthread_attr_setdetachstate(&attributes, PTHREAD_CREATE_DETACHED);
        pthread_attr_setstacksize(&attributes, SPAWNER_STACK_BYTES);
        error = pthread_create(&thread, &attributes, spawn_keeper, NULL);
        pthread_attr_destroy(&attributes);
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    if (error) close(keeper.pidfd);
    else
        while (sem_wait(&keeper.started) && errno == EINTR) {}
}
