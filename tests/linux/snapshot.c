// A guest program for the snapshot tests (run.sh): it is snapshotted while it runs, killed, and
// restored in another worker, where it must go on as if nothing had happened.
//
//   snapshot counter N      prints "ids PID TID", then "count I" every 20 ms for I < N, then
//                           "ids PID TID" again and "done"; the monotonic clock must never go
//                           back, and a restore keeps the pid and the tid
//   snapshot state GO_FILE  sets up a pipe holding bytes, an eventfd, a timerfd, an epoll
//                           instance and a thread blocked in read(), prints "ready", and waits
//                           for GO_FILE; then checks each of them and prints "PASSED". The
//                           thread prints "reader PID TID" before it blocks and after. It also
//                           has /etc/hostname open partway, and a listening loopback socket,
//                           which a restore closes: its port is free again. A shared
//                           anonymous mapping split into three regions and a hole in one
//                           granule keeps its bytes, its protections and the hole, and stays
//                           shared with a fork child ("shared kept", "shared after fork"); the
//                           main thread's robust list head stays ("robust list kept")
//
// Output goes straight to descriptor 1 (dprintf), so that no stdio buffer is in a snapshot.

#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/syscall.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <sys/timerfd.h>
#include <time.h>
#include <unistd.h>

static int64_t monotonic_ns(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (int64_t)now.tv_sec * 1000000000 + now.tv_nsec;
}

static int64_t last_ns;

static void print_ids(const char *what) {
    dprintf(1, "%s %d %ld\n", what, (int)getpid(), (long)syscall(SYS_gettid));
}

// The monotonic clock goes on from where the snapshot was taken.
static void check_monotonic(void) {
    int64_t now = monotonic_ns();
    if (now < last_ns) {
        dprintf(1, "monotonic went back by %lld ns\n", (long long)(last_ns - now));
        exit(1);
    }
    last_ns = now;
}

static void pause_ms(int ms) {
    struct timespec delay = {0, ms * 1000000L};
    while (nanosleep(&delay, &delay) && errno == EINTR) {}
}

static int counter(int count) {
    print_ids("ids");
    for (int i = 0; i < count; ++i) {
        check_monotonic();
        dprintf(1, "count %d\n", i);
        pause_ms(20);
    }
    // An absolute sleep on the monotonic clock ends soon, whatever the host's clock says.
    struct timespec until;
    clock_gettime(CLOCK_MONOTONIC, &until);
    until.tv_nsec += 10000000;
    if (until.tv_nsec >= 1000000000) until.tv_sec += 1, until.tv_nsec -= 1000000000;
    while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &until, NULL) == EINTR) {}
    check_monotonic();
    print_ids("ids");
    dprintf(1, "done\n");
    return 0;
}

static int blocked[2];

static void *reader(void *argument) {
    (void)argument;
    char buffer[32] = {0};
    print_ids("reader");
    ssize_t count = read(blocked[0], buffer, sizeof(buffer) - 1);
    dprintf(1, "thread read %zd: %s\n", count, count > 0 ? buffer : "");
    print_ids("reader");
    return NULL;
}

static int fail(const char *what) {
    dprintf(1, "FAILED: %s (%s)\n", what, strerror(errno));
    return 1;
}

// A robust list with no entry: its head points at itself.
static struct {
    void *next;
    long futex_offset;
    void *pending;
} robust_head = {&robust_head, 0, NULL};

static int state(const char *go) {
    // Four shared pages: 0 read-write, 1 read-only, 2 unmapped, 3 read-write.
    long page = sysconf(_SC_PAGESIZE);
    unsigned char *shared = mmap(NULL, 4 * page, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_ANONYMOUS, -1, 0);
    if (shared == MAP_FAILED) return fail("shared mmap");
    for (int i = 0; i < 4; ++i) memset(shared + i * page, 0x40 + i, page);
    if (mprotect(shared + page, page, PROT_READ) || munmap(shared + 2 * page, page)) return fail("shared split");
    if (syscall(SYS_set_robust_list, &robust_head, sizeof(robust_head))) return fail("set_robust_list");
    int held[2];
    if (pipe(held) || pipe(blocked)) return fail("pipe");
    if (write(held[1], "held bytes", 10) != 10) return fail("write");
    int counter_fd = eventfd(7, EFD_CLOEXEC);
    int timer = timerfd_create(CLOCK_MONOTONIC, TFD_CLOEXEC);
    struct itimerspec every = {{0, 50000000}, {0, 50000000}};
    if (counter_fd < 0 || timer < 0 || timerfd_settime(timer, 0, &every, NULL)) return fail("eventfd/timerfd");
    int poller = epoll_create1(EPOLL_CLOEXEC);
    struct epoll_event watch = {.events = EPOLLIN, .data.u64 = 0x5eed};
    if (poller < 0 || epoll_ctl(poller, EPOLL_CTL_ADD, counter_fd, &watch)) return fail("epoll");
    int hostname = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
    char first[2];
    if (hostname < 0 || read(hostname, first, 2) != 2) return fail("/etc/hostname");
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    int listener = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (listener < 0 || bind(listener, (struct sockaddr *)&address, sizeof(address)) || listen(listener, 1) ||
        getsockname(listener, (struct sockaddr *)&address, &size))
        return fail("loopback listener");
    pthread_t thread;
    if (pthread_create(&thread, NULL, reader, NULL)) return fail("pthread_create");
    pause_ms(50); // the thread is in read() by now
    check_monotonic();
    dprintf(1, "ready\n");
    while (access(go, F_OK)) {
        check_monotonic();
        pause_ms(10);
    }
    dprintf(1, "go\n");

    if (write(blocked[1], "unblocked", 9) != 9) return fail("write to the blocked thread");
    if (pthread_join(thread, NULL)) return fail("pthread_join");
    char buffer[32] = {0};
    close(held[1]);
    ssize_t count = read(held[0], buffer, sizeof(buffer) - 1);
    dprintf(1, "pipe held %zd: %s\n", count, count > 0 ? buffer : "");
    if (read(held[0], buffer, sizeof(buffer)) != 0) return fail("the pipe's end");
    struct epoll_event ready;
    int events = epoll_wait(poller, &ready, 1, 1000);
    dprintf(1, "epoll %d 0x%llx\n", events, events == 1 ? (unsigned long long)ready.data.u64 : 0ull);
    uint64_t value = 0;
    if (read(counter_fd, &value, sizeof(value)) != sizeof(value)) return fail("eventfd read");
    dprintf(1, "eventfd %llu\n", (unsigned long long)value);
    if (read(timer, &value, sizeof(value)) != sizeof(value) || !value) return fail("timerfd read");
    dprintf(1, "timerfd fired\n");
    struct itimerspec left;
    if (timerfd_gettime(timer, &left) || (left.it_interval.tv_nsec != 50000000)) return fail("timerfd interval");
    // The open identity file goes on where it was.
    char rest[256] = {0}, whole[256] = {0};
    ssize_t rest_size = read(hostname, rest, sizeof(rest) - 1);
    int again = open("/etc/hostname", O_RDONLY | O_CLOEXEC);
    ssize_t whole_size = again < 0 ? -1 : read(again, whole, sizeof(whole) - 1);
    if (rest_size < 0 || whole_size != rest_size + 2 || memcmp(whole, first, 2) || strcmp(whole + 2, rest))
        return fail("/etc/hostname after the restore");
    dprintf(1, "hostname continued\n");
    // A socket does not survive a restore, and the port it held is free.
    errno = 0;
    if (read(listener, buffer, 1) >= 0 || errno != ECONNRESET) return fail("read from a restored socket");
    int second = socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (second < 0 || bind(second, (struct sockaddr *)&address, sizeof(address)) || listen(second, 1))
        return fail("the restored socket's port");
    dprintf(1, "socket reset, port free\n");
    // The shared mapping: its bytes, and the hole, which mincore finds unmapped (ENOMEM).
    unsigned char vector;
    if (shared[0] != 0x40 || shared[page] != 0x41 || shared[3 * page + page - 1] != 0x43)
        return fail("the shared mapping's bytes");
    errno = 0;
    if (mincore(shared + 2 * page, page, &vector) == 0 || errno != ENOMEM) return fail("the shared mapping's hole");
    if (mincore(shared + page, page, &vector)) return fail("the shared mapping's read-only page");
    dprintf(1, "shared kept\n");
    pid_t child = fork();
    if (child < 0) return fail("fork");
    if (!child) {
        shared[0] = 0x50;
        shared[3 * page] = 0x53;
        _exit(0);
    }
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status) || WEXITSTATUS(status))
        return fail("the fork child");
    if (shared[0] != 0x50 || shared[3 * page] != 0x53) return fail("the shared mapping after a fork");
    dprintf(1, "shared after fork\n");
    void *head = NULL;
    size_t head_size = 0;
    if (syscall(SYS_get_robust_list, 0, &head, &head_size) || head != &robust_head || head_size != sizeof(robust_head))
        return fail("the robust list after the restore");
    dprintf(1, "robust list kept\n");
    check_monotonic();
    dprintf(1, "PASSED\n");
    return 0;
}

int main(int argc, char **argv) {
    last_ns = monotonic_ns();
    if (argc == 3 && !strcmp(argv[1], "counter")) return counter(atoi(argv[2]));
    if (argc == 3 && !strcmp(argv[1], "state")) return state(argv[2]);
    dprintf(2, "usage: snapshot counter N | snapshot state GO_FILE\n");
    return 2;
}
