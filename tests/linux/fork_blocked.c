// fork while the process's other threads are blocked in system calls, each kind of blocking call
// once, with buffers as large as the call allows. Linux's fork copies the calling thread alone: what
// a blocked thread holds is not in the child. Under a leak-checking worker (check K,
// tests/leak/run.sh) each child's end shows whether anything the runtime kept for one of those
// calls was left with no owner in the child (core/task/call_memory.h says how a call's memory is
// the task's).
//
// splice and tee are not here: the worker answers EINVAL for every pair, before any wait
// (90-known-defects.md).
//
// Then a signal without SA_RESTART ends every call: each returns EINTR, or how much it wrote
// first, as Linux's do; with SA_RESTART, the open of a FIFO goes on waiting. Prints "ok NAME" or
// "FAIL NAME: DETAIL", then "DONE"; exit 0 when all passed.
//
// With the argument "exec", the main thread calls execve instead, with the threads still blocked:
// Linux ends them, and the new program reports "ok exec-ends-blocked-threads".

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <arpa/inet.h>
#include <linux/futex.h>
#include <netinet/in.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/file.h>
#include <sys/ipc.h>
#include <sys/msg.h>
#include <sys/select.h>
#include <sys/sem.h>
#include <sys/sendfile.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <sys/timerfd.h>
#include <sys/uio.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum {
    BIG = 1 << 20,       // past any one transfer's limit (core/fd/file_io.h, GUEST_STREAM_CHUNK)
    MANY_FDS = 300,      // poll and ppoll arrays larger than a stack buffer would be
    EVENTS = 4096,       // epoll_wait's maxevents
    FORKS = 3,           // from the main thread, and as many from another
};

static int failures;

static void report(const char *name, int ok, const char *detail) {
    if (ok) printf("ok %s\n", name);
    else {
        printf("FAIL %s: %s\n", name, detail);
        ++failures;
    }
    fflush(stdout);
}

static void on_signal(int signal) { (void)signal; }

static void sleep_ms(int ms) {
    struct timespec tick = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&tick, &tick) && errno == EINTR) {}
}

// ---- The blocked calls ---------------------------------------------------------------------------

typedef struct Blocker Blocker;
struct Blocker {
    const char *name;
    // Prepares what the call needs (on the main thread, before any thread starts); 0 on success.
    int (*setup)(Blocker *);
    // Blocks; returns the call's result, with errno.
    long (*call)(Blocker *);
    int partial; // a write that may have written some first: a positive result is right too
    int fds[3];
    void *buffer;
    pthread_t thread;
    _Atomic int entered;
    long result;
    int error;
};

static char directory[] = "/tmp/fork_blocked.XXXXXX";
static uint32_t futex_word;
static int msg_queue = -1, semaphores = -1;
static pid_t sleeper = -1;

static int make_pipe(Blocker *b) { return pipe(b->fds); }
static int make_dgram(Blocker *b) { return socketpair(AF_UNIX, SOCK_DGRAM, 0, b->fds); }
static int make_stream(Blocker *b) { return socketpair(AF_UNIX, SOCK_STREAM, 0, b->fds); }
static int make_big(Blocker *b) { return (b->buffer = malloc(BIG)) ? 0 : -1; }

static int pipe_big(Blocker *b) { return make_pipe(b) || make_big(b); }
static int dgram_big(Blocker *b) { return make_dgram(b) || make_big(b); }
static int stream_big(Blocker *b) { return make_stream(b) || make_big(b); }

// A pipe whose buffer is full: a write to it blocks.
static int full_pipe(Blocker *b) {
    if (pipe_big(b)) return -1;
    int flags = fcntl(b->fds[1], F_GETFL);
    fcntl(b->fds[1], F_SETFL, flags | O_NONBLOCK);
    memset(b->buffer, 'f', BIG);
    while (write(b->fds[1], b->buffer, 65536) > 0) {}
    return fcntl(b->fds[1], F_SETFL, flags);
}

// A datagram socket whose peer's queue is full: a send blocks.
static int full_dgram(Blocker *b) {
    if (dgram_big(b)) return -1;
    memset(b->buffer, 'd', BIG);
    while (send(b->fds[0], b->buffer, 4096, MSG_DONTWAIT) > 0) {}
    return 0;
}

// A stream socket whose peer reads nothing: a large write blocks part of the way.
static int full_stream(Blocker *b) {
    if (stream_big(b)) return -1;
    memset(b->buffer, 's', BIG);
    return 0;
}

static long call_read(Blocker *b) { return read(b->fds[0], b->buffer, BIG); }

static long call_readv(Blocker *b) {
    struct iovec parts[4];
    for (int i = 0; i < 4; ++i) parts[i] = (struct iovec){(char *)b->buffer + i * (BIG / 4), BIG / 4};
    return readv(b->fds[0], parts, 4);
}

static long call_pread_fifo(Blocker *b) { return read(b->fds[0], b->buffer, BIG); }

static long call_write_full(Blocker *b) { return write(b->fds[1], b->buffer, BIG); }

static long call_writev_full(Blocker *b) {
    struct iovec parts[2] = {{b->buffer, BIG / 2}, {(char *)b->buffer + BIG / 2, BIG / 2}};
    return writev(b->fds[1], parts, 2);
}

static long call_recv(Blocker *b) { return recv(b->fds[0], b->buffer, BIG, 0); }

static long call_recvmsg(Blocker *b) {
    static char control[65536];
    struct iovec data = {b->buffer, BIG};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control,
                             .msg_controllen = sizeof(control)};
    return recvmsg(b->fds[0], &message, 0);
}

static long call_recvmmsg(Blocker *b) {
    enum { COUNT = 8 };
    struct iovec data[COUNT];
    struct mmsghdr messages[COUNT];
    for (int i = 0; i < COUNT; ++i) {
        data[i] = (struct iovec){(char *)b->buffer + i * (BIG / COUNT), BIG / COUNT};
        messages[i] = (struct mmsghdr){.msg_hdr = {.msg_iov = &data[i], .msg_iovlen = 1}};
    }
    return recvmmsg(b->fds[0], messages, COUNT, 0, NULL);
}

static long call_send_full(Blocker *b) { return send(b->fds[0], b->buffer, 4096, 0); }

static long call_sendmsg_full(Blocker *b) {
    struct iovec data = {b->buffer, 4096};
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1};
    return sendmsg(b->fds[0], &message, 0);
}

static long call_write_stream(Blocker *b) { return write(b->fds[0], b->buffer, BIG); }

static int many_fds(Blocker *b) {
    if (make_pipe(b)) return -1;
    struct pollfd *polls = calloc(MANY_FDS, sizeof(*polls));
    if (!polls) return -1;
    for (int i = 0; i < MANY_FDS; ++i) polls[i] = (struct pollfd){.fd = b->fds[0], .events = POLLIN};
    b->buffer = polls;
    return 0;
}

static long call_poll(Blocker *b) { return poll(b->buffer, MANY_FDS, -1); }
static long call_ppoll(Blocker *b) { return ppoll(b->buffer, MANY_FDS, NULL, NULL); }

static long call_select(Blocker *b) {
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(b->fds[0], &readable);
    return select(FD_SETSIZE, &readable, NULL, NULL, NULL);
}

static long call_pselect(Blocker *b) {
    fd_set readable;
    FD_ZERO(&readable);
    FD_SET(b->fds[0], &readable);
    return pselect(FD_SETSIZE, &readable, NULL, NULL, NULL, NULL);
}

static int make_epoll(Blocker *b) {
    if (make_pipe(b)) return -1;
    b->fds[2] = epoll_create1(0);
    struct epoll_event event = {.events = EPOLLIN};
    if (b->fds[2] < 0 || epoll_ctl(b->fds[2], EPOLL_CTL_ADD, b->fds[0], &event)) return -1;
    return (b->buffer = calloc(EVENTS, sizeof(struct epoll_event))) ? 0 : -1;
}

static long call_epoll_wait(Blocker *b) { return epoll_wait(b->fds[2], b->buffer, EVENTS, -1); }
static long call_epoll_pwait(Blocker *b) { return epoll_pwait(b->fds[2], b->buffer, EVENTS, -1, NULL); }

static int no_setup(Blocker *b) { (void)b; return 0; }

static long call_futex(Blocker *b) {
    (void)b;
    return syscall(SYS_futex, &futex_word, FUTEX_WAIT_PRIVATE, 0, NULL, NULL, 0);
}

static long call_nanosleep(Blocker *b) {
    (void)b;
    struct timespec forever = {3600, 0};
    return nanosleep(&forever, NULL);
}

static long call_clock_nanosleep(Blocker *b) {
    (void)b;
    struct timespec forever = {3600, 0};
    int error = clock_nanosleep(CLOCK_MONOTONIC, 0, &forever, NULL);
    errno = error;
    return error ? -1 : 0;
}

static long call_sigsuspend(Blocker *b) {
    (void)b;
    sigset_t none;
    sigemptyset(&none);
    return sigsuspend(&none);
}

static long call_sigtimedwait(Blocker *b) {
    (void)b;
    sigset_t only;
    sigemptyset(&only);
    sigaddset(&only, SIGUSR2);
    // musl's sigtimedwait calls again after EINTR; the system call itself is what is tested.
    return syscall(SYS_rt_sigtimedwait, &only, NULL, NULL, 8);
}

static int make_listener(Blocker *b) {
    b->fds[0] = socket(AF_UNIX, SOCK_STREAM, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    snprintf(address.sun_path, sizeof(address.sun_path), "%s/listener", directory);
    return b->fds[0] < 0 || bind(b->fds[0], (struct sockaddr *)&address, sizeof(address)) || listen(b->fds[0], 4);
}

static long call_accept(Blocker *b) { return accept(b->fds[0], NULL, NULL); }

static int make_tcp(Blocker *b) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&address, &length))
        return -1;
    b->fds[1] = socket(AF_INET, SOCK_STREAM, 0);
    if (b->fds[1] < 0 || connect(b->fds[1], (struct sockaddr *)&address, sizeof(address))) return -1;
    b->fds[0] = accept(listener, NULL, NULL);
    close(listener);
    return b->fds[0] < 0 || make_big(b);
}

static long call_tcp_recv(Blocker *b) { return recv(b->fds[0], b->buffer, BIG, 0); }

static int make_eventfd(Blocker *b) { return (b->fds[0] = eventfd(0, 0)) < 0 || make_big(b); }
static long call_eventfd(Blocker *b) { return read(b->fds[0], b->buffer, 8); }

static int make_timerfd(Blocker *b) { return (b->fds[0] = timerfd_create(CLOCK_MONOTONIC, 0)) < 0 || make_big(b); }
static long call_timerfd(Blocker *b) { return read(b->fds[0], b->buffer, 8); }

static int make_signalfd(Blocker *b) {
    sigset_t only;
    sigemptyset(&only);
    sigaddset(&only, SIGUSR2);
    return (b->fds[0] = signalfd(-1, &only, 0)) < 0 || make_big(b);
}

static long call_signalfd(Blocker *b) { return read(b->fds[0], b->buffer, 16 * sizeof(struct signalfd_siginfo)); }

static int make_fifo(Blocker *b) {
    char path[64];
    snprintf(path, sizeof(path), "%s/fifo", directory);
    b->buffer = strdup(path);
    return mkfifo(path, 0600);
}

static long call_open_fifo(Blocker *b) { return open(b->buffer, O_RDONLY); }

static int make_fifo_reader(Blocker *b) {
    char path[64];
    snprintf(path, sizeof(path), "%s/fifo2", directory);
    if (mkfifo(path, 0600)) return -1;
    b->fds[0] = open(path, O_RDONLY | O_NONBLOCK);
    b->fds[1] = open(path, O_WRONLY); // kept: the read then waits for data, not for a writer
    if (b->fds[0] < 0 || b->fds[1] < 0) return -1;
    fcntl(b->fds[0], F_SETFL, fcntl(b->fds[0], F_GETFL) & ~O_NONBLOCK);
    return make_big(b);
}

static int make_flock(Blocker *b) {
    char path[64];
    snprintf(path, sizeof(path), "%s/lock", directory);
    b->fds[0] = open(path, O_RDWR | O_CREAT, 0600);
    b->fds[1] = open(path, O_RDWR); // another open file description: flock conflicts with it
    return b->fds[0] < 0 || b->fds[1] < 0 || flock(b->fds[0], LOCK_EX);
}

static long call_flock(Blocker *b) { return flock(b->fds[1], LOCK_EX); }

static int make_ofd_lock(Blocker *b) {
    char path[64];
    snprintf(path, sizeof(path), "%s/ofd", directory);
    b->fds[0] = open(path, O_RDWR | O_CREAT, 0600);
    b->fds[1] = open(path, O_RDWR);
    struct flock whole = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    return b->fds[0] < 0 || b->fds[1] < 0 || fcntl(b->fds[0], F_OFD_SETLK, &whole);
}

static long call_ofd_lock(Blocker *b) {
    struct flock whole = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    return fcntl(b->fds[1], F_OFD_SETLKW, &whole);
}

static int make_msg(Blocker *b) {
    msg_queue = msgget(IPC_PRIVATE, 0600);
    return msg_queue < 0 || make_big(b);
}

static long call_msgrcv(Blocker *b) { return msgrcv(msg_queue, b->buffer, 65536, 0, 0); }

static int make_sem(Blocker *b) {
    (void)b;
    semaphores = semget(IPC_PRIVATE, 1, 0600);
    return semaphores < 0;
}

static long call_semop(Blocker *b) {
    (void)b;
    struct sembuf take = {.sem_num = 0, .sem_op = -1};
    return semop(semaphores, &take, 1);
}

static int make_sleeper(Blocker *b) {
    (void)b;
    sleeper = fork();
    if (sleeper == 0) {
        pause();
        _exit(0);
    }
    return sleeper < 0;
}

static long call_wait(Blocker *b) {
    (void)b;
    int status;
    return waitpid(sleeper, &status, 0);
}

static int file_to_full_pipe(Blocker *b) {
    if (full_pipe(b)) return -1;
    char path[64];
    snprintf(path, sizeof(path), "%s/source", directory);
    b->fds[2] = open(path, O_RDWR | O_CREAT | O_TRUNC, 0600);
    return b->fds[2] < 0 || write(b->fds[2], b->buffer, BIG) != BIG;
}

static long call_sendfile(Blocker *b) {
    off_t offset = 0;
    return sendfile(b->fds[1], b->fds[2], &offset, BIG);
}

static Blocker blockers[] = {
    {"read-pipe", pipe_big, call_read, 0},
    {"readv-pipe", pipe_big, call_readv, 0},
    {"read-fifo", make_fifo_reader, call_pread_fifo, 0},
    {"write-full-pipe", full_pipe, call_write_full, 1},
    {"writev-full-pipe", full_pipe, call_writev_full, 1},
    {"recv-dgram", dgram_big, call_recv, 0},
    {"recvmsg-dgram", dgram_big, call_recvmsg, 0},
    {"recvmmsg-dgram", dgram_big, call_recvmmsg, 0},
    {"recv-stream", stream_big, call_recv, 0},
    {"recvmsg-stream", stream_big, call_recvmsg, 0},
    {"send-full-dgram", full_dgram, call_send_full, 0},
    {"sendmsg-full-dgram", full_dgram, call_sendmsg_full, 0},
    {"write-full-stream", full_stream, call_write_stream, 1},
    {"recv-tcp", make_tcp, call_tcp_recv, 0},
    {"poll", many_fds, call_poll, 0},
    {"ppoll", many_fds, call_ppoll, 0},
    {"select", make_pipe, call_select, 0},
    {"pselect", make_pipe, call_pselect, 0},
    {"epoll-wait", make_epoll, call_epoll_wait, 0},
    {"epoll-pwait", make_epoll, call_epoll_pwait, 0},
    {"futex", no_setup, call_futex, 0},
    {"nanosleep", no_setup, call_nanosleep, 0},
    {"clock-nanosleep", no_setup, call_clock_nanosleep, 0},
    {"sigsuspend", no_setup, call_sigsuspend, 0},
    {"sigtimedwait", no_setup, call_sigtimedwait, 0},
    {"accept", make_listener, call_accept, 0},
    {"read-eventfd", make_eventfd, call_eventfd, 0},
    {"read-timerfd", make_timerfd, call_timerfd, 0},
    {"read-signalfd", make_signalfd, call_signalfd, 0},
    {"open-fifo", make_fifo, call_open_fifo, 0},
    {"flock", make_flock, call_flock, 0},
    {"ofd-lock", make_ofd_lock, call_ofd_lock, 0},
    {"msgrcv", make_msg, call_msgrcv, 0},
    {"semop", make_sem, call_semop, 0},
    {"waitpid", make_sleeper, call_wait, 0},
    {"sendfile-full-pipe", file_to_full_pipe, call_sendfile, 1},
};
enum { BLOCKERS = sizeof(blockers) / sizeof(blockers[0]) };

static void *run_blocker(void *argument) {
    Blocker *b = argument;
    // SIGUSR2 stays for sigtimedwait and the signalfd, which never get it: blocked in every thread.
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    pthread_sigmask(SIG_BLOCK, &usr2, NULL);
    b->entered = 1;
    errno = 0;
    b->result = b->call(b);
    b->error = errno;
    return NULL;
}

// ---- A restarted open ----------------------------------------------------------------------------

// With SA_RESTART the signal does not end the open of a FIFO: it waits on, and opens once a writer
// comes, as Linux's does.
static char restart_path[64];
static _Atomic int restart_entered;
static int restart_result = -2, restart_error;

static void *restart_opener(void *argument) {
    (void)argument;
    restart_entered = 1;
    restart_result = open(restart_path, O_RDONLY);
    restart_error = errno;
    return NULL;
}

static void check_restarted_open(void) {
    snprintf(restart_path, sizeof(restart_path), "%s/restart", directory);
    struct sigaction action = {.sa_handler = on_signal, .sa_flags = SA_RESTART}, old;
    pthread_t thread;
    if (mkfifo(restart_path, 0600) || sigaction(SIGUSR1, &action, &old) ||
        pthread_create(&thread, NULL, restart_opener, NULL)) {
        report("open-fifo-restart", 0, "setup failed");
        return;
    }
    while (!restart_entered) sleep_ms(1);
    sleep_ms(100);
    pthread_kill(thread, SIGUSR1);
    sleep_ms(100);
    int writer = open(restart_path, O_WRONLY);
    pthread_join(thread, NULL);
    sigaction(SIGUSR1, &old, NULL);
    char detail[96];
    snprintf(detail, sizeof(detail), "open returned %d, errno %d (%s)", restart_result, restart_error,
             strerror(restart_error));
    report("open-fifo-restart", writer >= 0 && restart_result >= 0, detail);
    if (writer >= 0) close(writer);
    if (restart_result >= 0) close(restart_result);
}

// ---- The forks -----------------------------------------------------------------------------------

// Children that end at once: what they did not inherit must not be left to them.
static int fork_children(void) {
    int ok = 1;
    for (int i = 0; i < FORKS; ++i) {
        pid_t pid = fork();
        if (pid == 0) _exit(7);
        int status = 0;
        ok = ok && pid > 0 && waitpid(pid, &status, 0) == pid && WIFEXITED(status) && WEXITSTATUS(status) == 7;
        sleep_ms(10);
    }
    return ok;
}

static void *forking_thread(void *result) {
    *(int *)result = fork_children();
    return NULL;
}

static void clean_up(void) {
    if (sleeper > 0) {
        kill(sleeper, SIGKILL);
        waitpid(sleeper, NULL, 0);
    }
    if (msg_queue >= 0) msgctl(msg_queue, IPC_RMID, NULL);
    if (semaphores >= 0) semctl(semaphores, 0, IPC_RMID);
    static const char *const made[] = {"listener", "fifo", "fifo2", "lock", "ofd", "source", "restart"};
    for (size_t i = 0; i < sizeof(made) / sizeof(made[0]); ++i) {
        char path[64];
        snprintf(path, sizeof(path), "%s/%s", directory, made[i]);
        unlink(path);
    }
    rmdir(directory);
}

// "exec": the blocked threads end with the process's execve (Linux kills them), and the new program
// cleans up after the old one with what it was handed.
static int exec_blocked(int started) {
    char sleeper_text[16], queue_text[16], semaphores_text[16];
    snprintf(sleeper_text, sizeof(sleeper_text), "%d", (int)sleeper);
    snprintf(queue_text, sizeof(queue_text), "%d", msg_queue);
    snprintf(semaphores_text, sizeof(semaphores_text), "%d", semaphores);
    char *const argv[] = {"fork_blocked", "after-exec", directory, sleeper_text, queue_text, semaphores_text, NULL};
    printf("exec with %d blocked calls\n", started);
    fflush(stdout);
    alarm(30); // kept across execve: an exec that waits for the threads ends the test
    execv("/proc/self/exe", argv);
    report("exec-ends-blocked-threads", 0, strerror(errno));
    return 1;
}

static int after_exec(char **argv) {
    alarm(0);
    snprintf(directory, sizeof(directory), "%s", argv[2]);
    sleeper = atoi(argv[3]);
    msg_queue = atoi(argv[4]);
    semaphores = atoi(argv[5]);
    clean_up();
    report("exec-ends-blocked-threads", 1, "");
    return 0;
}

int main(int argc, char **argv) {
    if (argc == 6 && !strcmp(argv[1], "after-exec")) return after_exec(argv);
    int exec_mode = argc == 2 && !strcmp(argv[1], "exec");
    if (!mkdtemp(directory)) {
        report("setup", 0, "mkdtemp");
        return 1;
    }
    struct sigaction action = {.sa_handler = on_signal}; // no SA_RESTART: the calls end with EINTR
    sigaction(SIGUSR1, &action, NULL);
    sigset_t usr2;
    sigemptyset(&usr2);
    sigaddset(&usr2, SIGUSR2);
    sigprocmask(SIG_BLOCK, &usr2, NULL);

    int started = 0;
    for (int i = 0; i < BLOCKERS; ++i) {
        Blocker *b = &blockers[i];
        for (int fd = 0; fd < 3; ++fd) b->fds[fd] = -1;
        if (b->setup(b)) {
            report(b->name, 0, "setup failed");
            b->name = NULL;
            continue;
        }
        if (pthread_create(&b->thread, NULL, run_blocker, b)) {
            report(b->name, 0, "pthread_create");
            b->name = NULL;
            continue;
        }
        ++started;
    }
    // Every thread in its call: it said it was about to make it, and has had time to.
    for (int i = 0; i < BLOCKERS; ++i)
        while (blockers[i].name && !blockers[i].entered) sleep_ms(1);
    sleep_ms(300);
    if (exec_mode) return exec_blocked(started);

    report("fork-main-thread", fork_children(), "a child did not end as it should");
    int from_thread = 0;
    pthread_t forker;
    report("fork-other-thread", !pthread_create(&forker, NULL, forking_thread, &from_thread) &&
                                    !pthread_join(forker, NULL) && from_thread,
           "a child did not end as it should");

    // A signal ends each call.
    for (int i = 0; i < BLOCKERS; ++i)
        if (blockers[i].name) pthread_kill(blockers[i].thread, SIGUSR1);
    for (int i = 0; i < BLOCKERS; ++i) {
        Blocker *b = &blockers[i];
        if (!b->name) continue;
        pthread_join(b->thread, NULL);
        char detail[96];
        snprintf(detail, sizeof(detail), "returned %ld, errno %d (%s)", b->result, b->error, strerror(b->error));
        report(b->name, (b->result == -1 && b->error == EINTR) || (b->partial && b->result > 0), detail);
    }

    check_restarted_open();
    clean_up();
    printf("DONE %d blocked calls\n", started);
    return failures != 0;
}
