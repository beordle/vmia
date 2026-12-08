// execve while the process has other threads (runtime/refactor/35-exec-phases.md, phase B: the
// call waits for them to end, as Linux's de_thread). Each case runs in a child of its own, whose
// first program starts threads and then calls execve on this file with "after CASE": the second
// program says how many threads it has, and what else the case checks. Prints the same lines
// natively and under the worker.
//   - threads that spin in guest code, and threads that wait in read, futex, ppoll, epoll_wait and
//     nanosleep;
//   - the same while another process sends signals that have a handler without pause: execve
//     does not fail with EINTR (only a fatal signal ends its wait);
//   - two threads that call execve at once: one of them runs the new program, alone;
//   - a thread that runs a vfork child: the new program is alone, and the child goes on to its own
//     execve (Linux ends the thread that waits for the child; the worker, whose child runs in the
//     process's memory, waits for it first).
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <linux/futex.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/syscall.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static const char *self;

static int64_t now_ms(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (int64_t)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static void pause_ms(long ms) {
    struct timespec t = {ms / 1000, (ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {}
}

static int count_threads(void) {
    DIR *dir = opendir("/proc/self/task");
    if (!dir) return -1;
    int count = 0;
    for (struct dirent *entry; (entry = readdir(dir));)
        if (entry->d_name[0] != '.') ++count;
    closedir(dir);
    return count;
}

// ---- The second program ---------------------------------------------------------------------------

static int after(char **argv) {
    const char *name = argv[2];
    printf("%s: threads %d\n", name, count_threads());
    if (!strcmp(name, "vfork")) {
        int status = 0;
        pid_t pid = wait(&status);
        printf("%s: child %s, status %d\n", name, pid > 0 ? "reaped" : "missing",
               WIFEXITED(status) ? WEXITSTATUS(status) : -1);
    }
    fflush(stdout);
    return 0;
}

// ---- The first program --------------------------------------------------------------------------

static void run_again(const char *name, const char *extra) {
    char *args[] = {(char *)self, "after", (char *)name, (char *)extra, NULL};
    execv(self, args);
    printf("%s: execve failed: %s\n", name, strerror(errno));
    fflush(stdout);
    _exit(1);
}

static atomic_int started;
static int pipe_ends[2];
static _Atomic uint32_t futex_word;
static int epoll_fd;

static void *spin(void *argument) {
    (void)argument;
    atomic_fetch_add(&started, 1);
    for (volatile uint64_t i = 0;; ++i) {}
    return NULL;
}

static void *in_read(void *argument) {
    (void)argument;
    atomic_fetch_add(&started, 1);
    char byte;
    for (;;) read(pipe_ends[0], &byte, 1);
    return NULL;
}

static void *in_futex(void *argument) {
    (void)argument;
    atomic_fetch_add(&started, 1);
    for (;;) syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
    return NULL;
}

static void *in_ppoll(void *argument) {
    (void)argument;
    atomic_fetch_add(&started, 1);
    struct pollfd fd = {.fd = pipe_ends[0], .events = POLLIN};
    for (;;) ppoll(&fd, 1, NULL, NULL);
    return NULL;
}

static void *in_epoll(void *argument) {
    (void)argument;
    atomic_fetch_add(&started, 1);
    struct epoll_event event;
    for (;;) epoll_wait(epoll_fd, &event, 1, -1);
    return NULL;
}

static void *in_sleep(void *argument) {
    (void)argument;
    atomic_fetch_add(&started, 1);
    for (;;) sleep(100);
    return NULL;
}

static void start(void *(*body)(void *)) {
    pthread_t thread;
    if (pthread_create(&thread, NULL, body, NULL)) {
        perror("pthread_create");
        _exit(1);
    }
}

// Threads of every kind, each in its place (pause: the waits begin to sleep).
static void start_all(void) {
    if (pipe(pipe_ends)) _exit(1);
    epoll_fd = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN};
    epoll_ctl(epoll_fd, EPOLL_CTL_ADD, pipe_ends[0], &event);
    void *(*bodies[])(void *) = {spin, spin, in_read, in_futex, in_ppoll, in_epoll, in_sleep};
    int count = (int)(sizeof(bodies) / sizeof(bodies[0]));
    for (int i = 0; i < count; ++i) start(bodies[i]);
    while (atomic_load(&started) < count) sched_yield();
    pause_ms(50);
}

static void waiting_threads(void) {
    start_all();
    run_again("threads", NULL);
}

static void on_signal(int signal) { (void)signal; }

// Another process sends SIGURG, which has a handler here (and is ignored by default in the new
// program), as fast as it can until this one has run again.
static void signal_flood(void) {
    struct sigaction action = {.sa_handler = on_signal};
    sigaction(SIGURG, &action, NULL);
    pid_t target = getpid();
    pid_t sender = fork();
    if (!sender) {
        for (int64_t end = now_ms() + 400; now_ms() < end;)
            if (kill(target, SIGURG)) break;
        _exit(0);
    }
    pause_ms(20);
    start_all();
    run_again("signals", NULL);
}

static pthread_barrier_t both;

static void *exec_too(void *argument) {
    (void)argument;
    pthread_barrier_wait(&both);
    run_again("two", NULL);
    return NULL;
}

static void two_at_once(void) {
    pthread_barrier_init(&both, NULL, 2);
    start(spin);
    start(exec_too);
    pthread_barrier_wait(&both);
    run_again("two", NULL);
}

static void *vfork_thread(void *argument) {
    (void)argument;
    pid_t pid = vfork();
    if (!pid) {
        // The child: in the process's memory until it calls execve, which the other thread's waits for.
        struct timespec delay = {0, 200 * 1000000L};
        syscall(SYS_nanosleep, &delay, NULL);
        char *args[] = {(char *)self, "child", NULL};
        syscall(SYS_execve, self, args, NULL);
        syscall(SYS_exit, 127);
    }
    for (;;) pause();
    return NULL;
}

static void running_vfork(void) {
    start(vfork_thread);
    pause_ms(20);
    run_again("vfork", NULL);
}

static void run_case(const char *name, void (*body)(void)) {
    fflush(stdout);
    pid_t pid = fork();
    if (!pid) {
        body();
        _exit(1);
    }
    int status;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {}
    printf("%s: exit %d\n", name, WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status));
    fflush(stdout);
}

int main(int argc, char **argv) {
    self = argv[0];
    if (argc > 2 && !strcmp(argv[1], "after")) return after(argv);
    if (argc > 1 && !strcmp(argv[1], "child")) return 7;
    setvbuf(stdout, NULL, _IOLBF, 0);
    static const struct {
        const char *name;
        void (*body)(void);
    } cases[] = {{"threads", waiting_threads}, {"signals", signal_flood}, {"two", two_at_once}, {"vfork", running_vfork}};
    // A case's name runs that case alone.
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i)
        if (argc < 2 || !strcmp(argv[1], cases[i].name)) run_case(cases[i].name, cases[i].body);
    return 0;
}
