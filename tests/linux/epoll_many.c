// A round trip through a server's epoll costs about the same whether the epoll also watches four
// idle connections or a thousand: Linux's epoll_wait looks at what became ready (its ready list),
// not at every watched descriptor, and a process that waits looks at what woke it. A Windows
// program under Wine talks to its server (wineserver) this way, and the server watches every
// client's pipes and sockets; a runtime whose wait, or whose relay of another process's wake,
// looked at every watch made each server call cost what the server watched.
//
// A server process watches IDLE idle descriptors (TCP loopback connections, socket pairs and pipes)
// and one request pipe; a client process does round trips through it. The test measures the
// server's CPU time per round trip with FEW idle descriptors and with MANY, and fails when it is
// more than RATIO times as much with many. Each measure is the best of a few, interleaved, so
// that a busy machine does not fail it: on a loaded machine a round trip under the worker is now
// about 3 us, now 15 to 35 us, with few idle descriptors as with many (a mode whose cost does not
// grow from 300 to 1050 idle descriptors; not explained yet, refactor/21-object-scope.md 5.4), so
// it takes at least MIN_TRIES and at most TRIES, and stops once the best with many is within
// RATIO of the best with few, or the median within RATIO of the median: a single cheap try with few
// (seen on the native kernel: 1.7 us once, 8 to 10 us in the other 19 tries, with few as with many)
// moves the best but not the median, and a cost that grows with the watches moves both. A failure
// prints every try.
#define _GNU_SOURCE
#include <netinet/in.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

enum { FEW = 4, MANY_TCP = 300, MANY_PAIRS = 150, MANY_PIPES = 600, ROUNDS = 1500, MIN_TRIES = 5, TRIES = 20 };
static const double RATIO = 2.5;

static double cpu_us(void) {
    struct rusage usage;
    getrusage(RUSAGE_SELF, &usage);
    return (usage.ru_utime.tv_sec + usage.ru_stime.tv_sec) * 1e6 + usage.ru_utime.tv_usec + usage.ru_stime.tv_usec;
}

static int watch(int epoll, int fd) {
    struct epoll_event event = {.events = EPOLLIN, .data.u32 = 1};
    if (epoll_ctl(epoll, EPOLL_CTL_ADD, fd, &event) == 0) return 0;
    perror("epoll_ctl");
    return -1;
}

// In a child: the server, with `tcp` loopback connections, `pairs` socket pairs and `pipes` pipes
// idle; it writes its CPU time per round trip to `report`.
static int serve(int tcp, int pairs, int pipes, int report) {
    int epoll = epoll_create1(0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof address;
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    if (epoll < 0 || listener < 0 || bind(listener, (void *)&address, sizeof address) ||
        getsockname(listener, (void *)&address, &length) || listen(listener, 1024)) {
        perror("setup");
        return 1;
    }
    for (int i = 0; i < tcp; ++i) {
        int client = socket(AF_INET, SOCK_STREAM, 0);
        if (client < 0 || connect(client, (void *)&address, sizeof address)) {
            perror("connect");
            return 1;
        }
        int server = accept(listener, NULL, NULL);
        if (server < 0 || watch(epoll, server)) return 1;
    }
    for (int i = 0; i < pairs; ++i) {
        int pair[2];
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, pair) || watch(epoll, pair[0])) return 1;
    }
    for (int i = 0; i < pipes; ++i) {
        int ends[2];
        if (pipe(ends) || watch(epoll, ends[0])) return 1;
    }
    int request[2], reply[2];
    if (pipe(request) || pipe(reply)) return 1;
    struct epoll_event event = {.events = EPOLLIN, .data.u32 = 0};
    if (epoll_ctl(epoll, EPOLL_CTL_ADD, request[0], &event)) return 1;
    pid_t client = fork();
    if (client == 0) {
        close(request[0]);
        close(reply[1]);
        char byte = 1;
        for (int i = 0; i < ROUNDS; ++i)
            if (write(request[1], &byte, 1) != 1 || read(reply[0], &byte, 1) != 1) _exit(2);
        _exit(0);
    }
    close(request[1]);
    close(reply[0]);
    double start = cpu_us();
    int rounds = 0;
    while (rounds < ROUNDS) {
        struct epoll_event ready[16];
        int count = epoll_wait(epoll, ready, 16, -1);
        for (int i = 0; i < count; ++i) {
            if (ready[i].data.u32 != 0) {
                fprintf(stderr, "an idle descriptor is ready\n");
                return 1;
            }
            char byte;
            if (read(request[0], &byte, 1) != 1 || write(reply[1], &byte, 1) != 1) return 1;
            ++rounds;
        }
    }
    double per_round = (cpu_us() - start) / ROUNDS;
    int status;
    if (waitpid(client, &status, 0) != client || status != 0) return 1;
    return write(report, &per_round, sizeof per_round) == sizeof per_round ? 0 : 1;
}

static double measure(int tcp, int pairs, int pipes) {
    int ends[2];
    if (pipe(ends)) return -1;
    pid_t server = fork();
    if (server == 0) {
        close(ends[0]);
        _exit(serve(tcp, pairs, pipes, ends[1]));
    }
    close(ends[1]);
    double per_round = -1;
    if (read(ends[0], &per_round, sizeof per_round) != sizeof per_round) per_round = -1;
    close(ends[0]);
    int status;
    if (waitpid(server, &status, 0) != server || status != 0) return -1;
    return per_round;
}

static int ascending(const void *a, const void *b) {
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

// The median of column `which` of the first `count` tries.
static double median(double tries[][2], int count, int which) {
    double sorted[TRIES];
    for (int i = 0; i < count; ++i) sorted[i] = tries[i][which];
    qsort(sorted, count, sizeof *sorted, ascending);
    return sorted[count / 2];
}

// The clock's grain: a round trip that costs less than 1 us is cheap enough.
static int grew(double few, double many) { return many > RATIO * (few < 1 ? 1 : few); }

int main(void) {
    // Each server holds about 2 * (MANY_TCP + MANY_PAIRS + MANY_PIPES) descriptors.
    struct rlimit limit;
    getrlimit(RLIMIT_NOFILE, &limit);
    limit.rlim_cur = limit.rlim_max;
    setrlimit(RLIMIT_NOFILE, &limit);
    double scale = 1;
    rlim_t want = 2 * (MANY_TCP + MANY_PAIRS + MANY_PIPES) + 64;
    if (limit.rlim_cur != RLIM_INFINITY && limit.rlim_cur < want) scale = (double)(limit.rlim_cur - 64) / (want - 64);
    int tcp = (int)(MANY_TCP * scale), pairs = (int)(MANY_PAIRS * scale), pipes = (int)(MANY_PIPES * scale);
    double few = 0, many = 0, tries[TRIES][2];
    int try = 0, slower = 1;
    while (try < TRIES) {
        double a = measure(FEW, FEW, FEW), b = measure(tcp, pairs, pipes);
        if (a < 0 || b < 0) {
            fprintf(stderr, "epoll_many: a server failed\n");
            return 1;
        }
        tries[try][0] = a;
        tries[try][1] = b;
        if (try == 0 || a < few) few = a;
        if (try == 0 || b < many) many = b;
        ++try;
        slower = grew(few, many) && grew(median(tries, try, 0), median(tries, try, 1));
        if (try >= MIN_TRIES && !slower) break;
    }
    if (few < 1) few = 1;
    printf("epoll_many: %.1f us per round trip with %d idle, %.1f with %d (%d tries)\n", few, 3 * FEW, many,
           tcp + pairs + pipes, try);
    if (slower) {
        printf("epoll_many: %.1f times as much with many idle descriptors\n", many / few);
        for (int i = 0; i < try; ++i) printf("epoll_many: try %d: %.1f us with few, %.1f with many\n", i, tries[i][0], tries[i][1]);
        return 1;
    }
    printf("epoll_many ok\n");
    return 0;
}
