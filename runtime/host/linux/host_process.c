// The host processes of a Linux instance (host_process.h): liveness, parents, reaping, keepers.

#include "host_process.h"
#include "syscall_filter.h"
#include "../../core/sys_process.h"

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

// The state and the parent of host process `pid`, from /proc/PID/stat. 0, or -1 when it is gone.
static int read_stat(pid_t pid, char *state, pid_t *parent) {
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
    if (!end || sscanf(end + 1, " %c %d", state, &ppid) != 2) return -1;
    *parent = (pid_t)ppid;
    return 0;
}

int linux_host_alive(void *context, int64_t pid) {
    (void)context;
    if (pid <= 0 || (kill((pid_t)pid, 0) && errno != EPERM)) return 0;
    char state;
    pid_t parent;
    // Without /proc, what kill says.
    return read_stat((pid_t)pid, &state, &parent) || (state != 'Z' && state != 'X');
}

pid_t linux_host_parent(pid_t pid) {
    char state;
    pid_t parent;
    return read_stat(pid, &state, &parent) ? -1 : parent;
}

// ---- Reaping ------------------------------------------------------------------------------------

pid_t linux_reap_child(Instance *instance, int *status, struct rusage *usage) {
    for (;;) {
        // A look first, which leaves the child as it is: one that ended keeps its pid, and its
        // keeper the memory it walks, until the keeper is done.
        siginfo_t info;
        memset(&info, 0, sizeof(info));
        if (waitid(P_ALL, 0, &info, WEXITED | WSTOPPED | WCONTINUED | WNOHANG | WNOWAIT | __WALL) || !info.si_pid)
            return 0;
        if (info.si_code == CLD_EXITED || info.si_code == CLD_KILLED || info.si_code == CLD_DUMPED)
            kernel_instance_process_ending(instance, info.si_pid);
        pid_t pid = wait4(info.si_pid, status, WNOHANG | WUNTRACED | WCONTINUED | __WALL, usage);
        if (pid > 0) return pid;
    }
}

// ---- The keeper ---------------------------------------------------------------------------------

// What the keeper needs, in the memory it shares with the worker.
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
    if ((!kept || !syscall(SYS_close_range, 0, kept - 1, 0)) && !syscall(SYS_close_range, kept + 1, ~0U, 0)) return;
    for (int fd = 0; fd < DESCRIPTORS_WITHOUT_CLOSE_RANGE; ++fd)
        if (fd != kept) close(fd);
}

// The keeper itself: a host process of its own, in the worker's address space.
static int keeper_main(void *argument) {
    (void)argument;
    close_all_but(keeper.pidfd);
    // The first worker starts its keeper before it installs its system call filter, which a clone
    // without CLONE_THREAD does not share: the keeper installs its own (host/linux/syscall_filter.h).
    if (linux_syscall_filter_install()) _exit(125);
    atomic_store(&keeper.closed, 1);
    syscall(SYS_futex, &keeper.closed, FUTEX_WAKE, 1, NULL, NULL, 0);
    prctl(PR_SET_NAME, "elfrun-keeper", 0, 0, 0);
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
    keeper.pidfd = (int)syscall(SYS_pidfd_open, keeper.worker, 0);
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
