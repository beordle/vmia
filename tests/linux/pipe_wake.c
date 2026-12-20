// A thread that sleeps for a pipe whose other end another process writes: the worker wakes it
// from that process itself, without its process's relay thread (refactor/14-unix-sockets.md, 7.1).
// A Windows program under Wine makes each of its calls to the Wine server so: a request down one
// pipe, a reply up another, the server in epoll.
//
// pipe_wake all          what must hold whichever way the sleeper is woken; prints "pipe_wake ok":
//                        many threads of one process each sleeping for its own pipe (more than the
//                        doorbell's slots), epoll and poll over pipes of several writers, a signal
//                        that interrupts a sleep (EINTR) or restarts it (SA_RESTART), timeouts, a
//                        writer later than a slot is held, two readers of one pipe, SIGSTOP and
//                        SIGCONT, SIGKILL of a sleeper
// pipe_wake host-service with stdin a host pipe written a moment later: a child's epoll of it, which
//                        only this process holds, while this one polls pipes (the relay's service
//                        still runs); prints "pipe_wake host-service ok"
// pipe_wake rt [ROUNDS]  round trips of 64 bytes between two processes, the server reading its
//                        request pipe, waiting in epoll_wait, in poll, or in epoll_wait with a TCP
//                        socket among the pipes; prints "rt read N ns" ...
#define _GNU_SOURCE
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

#define CHECK(cond)                                                                                \
    do {                                                                                           \
        if (!(cond)) {                                                                             \
            fprintf(stderr, "pipe_wake: %s:%d: %s (errno %d)\n", __FILE__, __LINE__, #cond, errno); \
            exit(1);                                                                               \
        }                                                                                          \
    } while (0)

static double now(void) {
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + (double)t.tv_nsec / 1e9;
}

static void sleep_ms(int ms) {
    struct timespec t = {ms / 1000, (long)(ms % 1000) * 1000000L};
    while (nanosleep(&t, &t) && errno == EINTR) {
    }
}

static void put(int fd, const void *data, size_t size) { CHECK(write(fd, data, size) == (ssize_t)size); }

static void get(int fd, void *data, size_t size) {
    ssize_t got;
    do got = read(fd, data, size);
    while (got < 0 && errno == EINTR);
    CHECK(got == (ssize_t)size);
}

// ---- Round trips ---------------------------------------------------------------------------------

enum { SERVE_READ, SERVE_EPOLL, SERVE_POLL, SERVE_EPOLL_INET };

static void serve(int how, int request, int reply) {
    char b[64];
    if (how == SERVE_READ) {
        while (read(request, b, sizeof(b)) == (ssize_t)sizeof(b)) put(reply, b, sizeof(b));
        _exit(0);
    }
    int ep = how == SERVE_EPOLL || how == SERVE_EPOLL_INET ? epoll_create1(0) : -1;
    if (how == SERVE_EPOLL_INET) {
        // A listening TCP socket nobody connects to beside the pipes, as a server's network sockets.
        int listener = socket(AF_INET, SOCK_STREAM, 0);
        struct sockaddr_in any = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
        CHECK(listener >= 0 && !bind(listener, (struct sockaddr *)&any, sizeof(any)) && !listen(listener, 1));
        struct epoll_event e = {.events = EPOLLIN, .data.fd = listener};
        CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, listener, &e));
    }
    struct pollfd fds[9];
    int n = 0;
    // Pipes nobody writes beside the request pipe, as a server's other clients.
    for (int i = 0; i < 8; ++i) {
        int idle[2];
        CHECK(!pipe(idle));
        fds[n++] = (struct pollfd){.fd = idle[0], .events = POLLIN};
    }
    fds[n++] = (struct pollfd){.fd = request, .events = POLLIN};
    if (ep >= 0)
        for (int i = 0; i < n; ++i) {
            struct epoll_event e = {.events = EPOLLIN, .data.fd = fds[i].fd};
            CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, fds[i].fd, &e));
        }
    for (;;) {
        int fd = -1;
        if (ep >= 0) {
            struct epoll_event e;
            int k = epoll_wait(ep, &e, 1, -1);
            if (k < 0 && errno == EINTR) continue;
            CHECK(k == 1);
            fd = e.data.fd;
        } else {
            int k = poll(fds, (nfds_t)n, -1);
            if (k < 0 && errno == EINTR) continue;
            CHECK(k == 1 && fds[n - 1].revents);
            fd = request;
        }
        if (read(fd, b, sizeof(b)) != (ssize_t)sizeof(b)) _exit(0);
        put(reply, b, sizeof(b));
    }
}

static double round_trips(int how, int rounds) {
    int request[2], reply[2];
    CHECK(!pipe(request) && !pipe(reply));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(request[1]);
        close(reply[0]);
        serve(how, request[0], reply[1]);
    }
    close(request[0]);
    close(reply[1]);
    char b[64];
    memset(b, 7, sizeof(b));
    for (int i = 0; i < 1000; ++i) put(request[1], b, sizeof(b)), get(reply[0], b, sizeof(b));
    double start = now();
    for (int i = 0; i < rounds; ++i) put(request[1], b, sizeof(b)), get(reply[0], b, sizeof(b));
    double took = now() - start;
    close(request[1]);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    close(reply[0]);
    return took / rounds * 1e9;
}

// ---- What must hold ------------------------------------------------------------------------------

enum { THREADS = 9 };

typedef struct {
    int fd;
    int rounds;
} Reader;

static void *read_rounds(void *argument) {
    Reader *reader = argument;
    for (int i = 0; i < reader->rounds; ++i) {
        int value;
        get(reader->fd, &value, sizeof(value));
        CHECK(value == i);
    }
    return NULL;
}

// Threads of this process sleep each for its own pipe, which a child writes in turns.
static void many_sleepers(void) {
    int pipes[THREADS][2];
    for (int i = 0; i < THREADS; ++i) CHECK(!pipe(pipes[i]));
    enum { ROUNDS = 300 };
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        for (int round = 0; round < ROUNDS; ++round)
            for (int i = 0; i < THREADS; ++i) {
                int t = (i * 5 + round) % THREADS;
                put(pipes[t][1], &round, sizeof(round));
                if (round % 50 == 0) sleep_ms(1);
            }
        _exit(0);
    }
    pthread_t threads[THREADS];
    Reader readers[THREADS];
    for (int i = 0; i < THREADS; ++i) {
        close(pipes[i][1]);
        readers[i] = (Reader){pipes[i][0], ROUNDS};
        CHECK(!pthread_create(&threads[i], NULL, read_rounds, &readers[i]));
    }
    for (int i = 0; i < THREADS; ++i) CHECK(!pthread_join(threads[i], NULL));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    for (int i = 0; i < THREADS; ++i) close(pipes[i][0]);
    printf("check many-sleepers\n");
}

// epoll and poll over pipes that several children write, each after its own pause.
static void multiplexed(int use_epoll) {
    enum { WRITERS = 6 };
    int pipes[WRITERS][2];
    pid_t children[WRITERS];
    for (int i = 0; i < WRITERS; ++i) {
        CHECK(!pipe(pipes[i]));
        children[i] = fork();
        CHECK(children[i] >= 0);
        if (!children[i]) {
            for (int k = 0; k < 20; ++k) {
                sleep_ms(1 + (i * 3 + k) % 7);
                put(pipes[i][1], &k, sizeof(k));
            }
            _exit(0);
        }
        close(pipes[i][1]);
    }
    int ep = use_epoll ? epoll_create1(0) : -1;
    struct pollfd fds[WRITERS];
    for (int i = 0; i < WRITERS; ++i) {
        fds[i] = (struct pollfd){.fd = pipes[i][0], .events = POLLIN};
        if (ep >= 0) {
            struct epoll_event e = {.events = EPOLLIN, .data.u32 = (uint32_t)i};
            CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, pipes[i][0], &e));
        }
    }
    int next[WRITERS] = {0}, open_ends = WRITERS;
    while (open_ends) {
        int ready[WRITERS], count = 0;
        if (ep >= 0) {
            struct epoll_event events[WRITERS];
            int k = epoll_wait(ep, events, WRITERS, 5000);
            CHECK(k > 0);
            for (int j = 0; j < k; ++j) ready[count++] = (int)events[j].data.u32;
        } else {
            int k = poll(fds, WRITERS, 5000);
            CHECK(k > 0);
            for (int i = 0; i < WRITERS; ++i)
                if (fds[i].revents) ready[count++] = i;
        }
        for (int j = 0; j < count; ++j) {
            int i = ready[j], value;
            ssize_t got = read(pipes[i][0], &value, sizeof(value));
            if (got == 0) {
                if (ep >= 0) CHECK(!epoll_ctl(ep, EPOLL_CTL_DEL, pipes[i][0], NULL));
                fds[i].fd = -1;
                --open_ends;
                CHECK(next[i] == 20);
                continue;
            }
            CHECK(got == (ssize_t)sizeof(value) && value == next[i]);
            ++next[i];
        }
    }
    for (int i = 0; i < WRITERS; ++i) {
        int status;
        CHECK(waitpid(children[i], &status, 0) == children[i] && WIFEXITED(status) && !WEXITSTATUS(status));
        close(pipes[i][0]);
    }
    if (ep >= 0) close(ep);
    printf("check %s-writers\n", use_epoll ? "epoll" : "poll");
}

static volatile sig_atomic_t handled;
static void on_signal(int signal) {
    (void)signal;
    ++handled;
}

// A child sleeps in a read of a pipe the parent writes; the parent signals it first.
static void interrupted(int restart) {
    int data[2], told[2];
    CHECK(!pipe(data) && !pipe(told));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        struct sigaction action = {.sa_handler = on_signal, .sa_flags = restart ? SA_RESTART : 0};
        CHECK(!sigaction(SIGUSR1, &action, NULL));
        char c = 'r';
        put(told[1], &c, 1);
        int value = 0;
        ssize_t got = read(data[0], &value, sizeof(value));
        if (restart) _exit(got == (ssize_t)sizeof(value) && value == 42 && handled == 1 ? 0 : 3);
        _exit(got < 0 && errno == EINTR && handled == 1 ? 0 : 4);
    }
    char c;
    get(told[0], &c, 1);
    sleep_ms(30); // asleep in its read by now
    CHECK(!kill(child, SIGUSR1));
    sleep_ms(30);
    int value = 42;
    put(data[1], &value, sizeof(value));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
    CHECK(WEXITSTATUS(status) == 0);
    close(data[0]), close(data[1]), close(told[0]), close(told[1]);
    printf("check signal-%s\n", restart ? "restart" : "eintr");
}

// Waits that end at their deadline, with another process holding the pipe's write end.
static void timeouts(void) {
    int p[2];
    CHECK(!pipe(p));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(p[0]);
        sleep_ms(400);
        _exit(0);
    }
    close(p[1]);
    struct pollfd fd = {.fd = p[0], .events = POLLIN};
    double start = now();
    CHECK(poll(&fd, 1, 50) == 0);
    double took = now() - start;
    CHECK(took >= 0.049 && took < 2.0);
    int ep = epoll_create1(0);
    struct epoll_event e = {.events = EPOLLIN};
    CHECK(!epoll_ctl(ep, EPOLL_CTL_ADD, p[0], &e));
    start = now();
    CHECK(epoll_wait(ep, &e, 1, 30) == 0);
    took = now() - start;
    CHECK(took >= 0.029 && took < 2.0);
    // The end of the writer is the reader's end of file: poll says so (POLLHUP).
    CHECK(poll(&fd, 1, 5000) == 1 && (fd.revents & POLLHUP));
    char c;
    CHECK(read(p[0], &c, 1) == 0);
    int status;
    CHECK(waitpid(child, &status, 0) == child);
    close(ep);
    close(p[0]);
    printf("check timeouts\n");
}

// A writer later than a sleeper's slot is held (a few milliseconds).
static void late_writer(void) {
    int p[2];
    CHECK(!pipe(p));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(p[0]);
        for (int i = 0; i < 2; ++i) {
            sleep_ms(25);
            put(p[1], &i, sizeof(i));
        }
        sleep_ms(25);
        int values[2] = {2, 3};
        put(p[1], values, sizeof(values));
        _exit(0);
    }
    close(p[1]);
    int value;
    for (int i = 0; i < 2; ++i) {
        get(p[0], &value, sizeof(value));
        CHECK(value == i);
    }
    int got[2];
    get(p[0], got, sizeof(got));
    CHECK(got[0] == 2 && got[1] == 3);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    close(p[0]);
    printf("check late-writer\n");
}

static void *read_one(void *argument) {
    int fd = *(int *)argument, value;
    get(fd, &value, sizeof(value));
    return (void *)(long)value;
}

// Two threads of this process sleep for the same pipe; each write wakes one of them.
static void two_readers(void) {
    int p[2];
    CHECK(!pipe(p));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(p[0]);
        sleep_ms(40);
        int values[2] = {5, 6};
        put(p[1], &values[0], sizeof(int));
        sleep_ms(10);
        put(p[1], &values[1], sizeof(int));
        _exit(0);
    }
    close(p[1]);
    pthread_t threads[2];
    for (int i = 0; i < 2; ++i) CHECK(!pthread_create(&threads[i], NULL, read_one, &p[0]));
    long sum = 0;
    for (int i = 0; i < 2; ++i) {
        void *value;
        CHECK(!pthread_join(threads[i], &value));
        sum += (long)value;
    }
    CHECK(sum == 11);
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status) && !WEXITSTATUS(status));
    close(p[0]);
    printf("check two-readers\n");
}

// SIGSTOP and SIGCONT of a sleeper, then SIGKILL of one.
static void stop_and_kill(void) {
    int data[2], back[2];
    CHECK(!pipe(data) && !pipe(back));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        int value;
        get(data[0], &value, sizeof(value));
        put(back[1], &value, sizeof(value));
        get(data[0], &value, sizeof(value)); // sleeps until killed
        _exit(5);
    }
    sleep_ms(30);
    CHECK(!kill(child, SIGSTOP));
    int status;
    CHECK(waitpid(child, &status, WUNTRACED) == child && WIFSTOPPED(status));
    int value = 9;
    put(data[1], &value, sizeof(value));
    sleep_ms(20);
    struct pollfd fd = {.fd = back[0], .events = POLLIN};
    CHECK(poll(&fd, 1, 0) == 0); // stopped: no answer yet
    CHECK(!kill(child, SIGCONT));
    get(back[0], &value, sizeof(value));
    CHECK(value == 9);
    sleep_ms(30);
    CHECK(!kill(child, SIGKILL));
    CHECK(waitpid(child, &status, 0) == child && WIFSIGNALED(status) && WTERMSIG(status) == SIGKILL);
    close(data[0]), close(data[1]), close(back[0]), close(back[1]);
    printf("check stop-kill\n");
}

// A host pipe (stdin, written from outside the instance a moment later) in a child's epoll, which
// the child no longer holds: only this process has it, so only this process's relay looks at it on
// the host (its service, refactor/07-instance.md). Meanwhile this process polls two pipes of the
// child with a short timeout, as a Wine client does, so that its thread is nearly always asleep for
// "any of several" (refactor/14-unix-sockets.md 7.1). The child's epoll_ctl asks every process that
// holds host descriptors to look at them again; that request must reach this process's service even
// when the poll's sleep takes the notification.
static int host_service(void) {
    struct stat status;
    if (fstat(0, &status) || !S_ISFIFO(status.st_mode)) {
        fprintf(stderr, "pipe_wake: host-service wants a pipe that is written later on stdin\n");
        return 2;
    }
    int result[2], idle[2];
    CHECK(!pipe(result) && !pipe(idle));
    pid_t child = fork();
    CHECK(child >= 0);
    if (!child) {
        close(result[0]), close(idle[0]);
        sleep_ms(50); // the parent polls by then
        int ep = epoll_create1(0);
        struct epoll_event e = {.events = EPOLLIN, .data.fd = 0};
        CHECK(ep >= 0 && !epoll_ctl(ep, EPOLL_CTL_ADD, 0, &e));
        close(0);
        int k = epoll_wait(ep, &e, 1, 5000);
        char c = k == 1 ? 'r' : 't';
        put(result[1], &c, 1);
        _exit(0);
    }
    close(result[1]), close(idle[1]);
    struct pollfd fds[2] = {{.fd = result[0], .events = POLLIN}, {.fd = idle[0], .events = POLLIN}};
    char answer = 0;
    while (!answer) {
        int k = poll(fds, 2, 2);
        CHECK(k >= 0 || errno == EINTR);
        if (k > 0 && (fds[0].revents & POLLIN)) get(result[0], &answer, 1);
    }
    CHECK(waitpid(child, NULL, 0) == child);
    if (answer != 'r') {
        fprintf(stderr, "pipe_wake: host-service: the child's epoll_wait timed out\n");
        return 1;
    }
    printf("pipe_wake host-service ok\n");
    return 0;
}

int main(int argc, char **argv) {
    setvbuf(stdout, NULL, _IONBF, 0);
    if (argc >= 2 && !strcmp(argv[1], "rt")) {
        int rounds = argc > 2 ? atoi(argv[2]) : 20000;
        printf("rt read %.0f ns\n", round_trips(SERVE_READ, rounds));
        printf("rt epoll %.0f ns\n", round_trips(SERVE_EPOLL, rounds));
        printf("rt poll %.0f ns\n", round_trips(SERVE_POLL, rounds));
        printf("rt epoll-inet %.0f ns\n", round_trips(SERVE_EPOLL_INET, rounds));
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "host-service")) return host_service();
    if (argc < 2 || strcmp(argv[1], "all")) {
        fprintf(stderr, "usage: pipe_wake all | pipe_wake host-service | pipe_wake rt [ROUNDS]\n");
        return 2;
    }
    many_sleepers();
    multiplexed(1);
    multiplexed(0);
    interrupted(0);
    interrupted(1);
    timeouts();
    late_writer();
    two_readers();
    stop_and_kill();
    printf("pipe_wake ok\n");
    return 0;
}
