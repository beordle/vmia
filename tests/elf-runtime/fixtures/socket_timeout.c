#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

enum { GUEST_SO_RCVTIMEO_NEW = 66, GUEST_SO_SNDTIMEO_NEW = 67 };

static volatile sig_atomic_t interruptions;

static void caught_signal(int signal) {
    (void)signal;
    ++interruptions;
}

static int64_t now_ms(void) {
    struct timespec time;
    assert(clock_gettime(CLOCK_MONOTONIC, &time) == 0);
    return (int64_t)time.tv_sec * 1000 + time.tv_nsec / 1000000;
}

static void check_elapsed(int64_t start) {
    int64_t elapsed = now_ms() - start;
    assert(elapsed >= 45 && elapsed <= 2000);
}

static void set_timeout(int fd, int option, long sec, long usec) {
    struct timeval value = {.tv_sec = sec, .tv_usec = usec};
    assert(setsockopt(fd, SOL_SOCKET, option, &value, sizeof(value)) == 0);
}

static void check_timeout(int fd, int option, long sec, long usec) {
    struct timeval value = {.tv_sec = -9, .tv_usec = -9};
    socklen_t size = sizeof(value);
    assert(getsockopt(fd, SOL_SOCKET, option, &value, &size) == 0);
    assert(size == sizeof(value) && value.tv_sec == sec && value.tv_usec == usec);
}

static int bind_loopback(int type, struct sockaddr_in *address) {
    int fd = socket(AF_INET, type, 0);
    assert(fd >= 0);
    *address = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(*address);
    assert(bind(fd, (struct sockaddr *)address, size) == 0);
    assert(getsockname(fd, (struct sockaddr *)address, &size) == 0 && address->sin_port);
    return fd;
}

static void check_options(int fd) {
    check_timeout(fd, SO_SNDTIMEO, 0, 0);
    check_timeout(fd, GUEST_SO_SNDTIMEO_NEW, 0, 0);
    struct timeval invalid = {.tv_sec = -1, .tv_usec = 1000000};
    assert(setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &invalid, sizeof(invalid)) == -1 && errno == EDOM);
    invalid.tv_usec = -1;
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &invalid, sizeof(invalid)) == -1 && errno == EDOM);
    assert(setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &invalid, sizeof(invalid.tv_sec)) == -1 && errno == EINVAL);

    set_timeout(fd, SO_SNDTIMEO, 1, 80000);
    check_timeout(fd, GUEST_SO_SNDTIMEO_NEW, 1, 80000);
    struct timeval clipped = {.tv_sec = -9, .tv_usec = -9};
    socklen_t size = sizeof(clipped.tv_sec);
    assert(getsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &clipped, &size) == 0);
    assert(size == sizeof(clipped.tv_sec) && clipped.tv_sec == 1 && clipped.tv_usec == -9);

    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        set_timeout(fd, GUEST_SO_RCVTIMEO_NEW, 0, 80000);
        _exit(0);
    }
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    check_timeout(fd, SO_RCVTIMEO, 0, 80000);
}

static void check_receive(int fd) {
    char byte;
    struct iovec iov = {&byte, 1};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
    int64_t start = now_ms();
    assert(read(fd, &byte, 1) == -1 && errno == EAGAIN);
    check_elapsed(start);
    start = now_ms();
    assert(recv(fd, &byte, 1, 0) == -1 && errno == EAGAIN);
    check_elapsed(start);
    start = now_ms();
    assert(recvmsg(fd, &message, 0) == -1 && errno == EAGAIN);
    check_elapsed(start);

    set_timeout(fd, SO_RCVTIMEO, -1, 0);
    check_timeout(fd, GUEST_SO_RCVTIMEO_NEW, 0, 0);
    assert(read(fd, &byte, 1) == -1 && errno == EAGAIN);
}

static void check_interruption(int receiver) {
    struct sigaction action = {.sa_handler = caught_signal, .sa_flags = SA_RESTART};
    assert(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGUSR1, &action, NULL) == 0);
    set_timeout(receiver, SO_RCVTIMEO, 1, 0);
    pid_t parent = getpid();
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        const struct timespec delay = {.tv_nsec = 100000000L};
        if (nanosleep(&delay, NULL) || kill(parent, SIGUSR1)) _exit(1);
        _exit(0);
    }
    char byte;
    int64_t start = now_ms();
    assert(read(receiver, &byte, 1) == -1 && errno == EINTR);
    assert(now_ms() - start < 900);
    assert(interruptions == 1);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void check_send(int sender, size_t size) {
    const int buf_size = 4096;
    assert(setsockopt(sender, SOL_SOCKET, SO_SNDBUF, &buf_size, sizeof(buf_size)) == 0);
    set_timeout(sender, GUEST_SO_SNDTIMEO_NEW, 0, 80000);
    char payload[16384] = {0};
    for (unsigned i = 0;; ++i) {
        assert(i < 2048);
        ssize_t count = send(sender, payload, size, MSG_DONTWAIT);
        if (count > 0) continue;
        assert(count == -1 && errno == EAGAIN);
        break;
    }

    struct iovec iov = {payload, size};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
    for (unsigned attempt = 0;; ++attempt) {
        assert(attempt < 12);
        int64_t start = now_ms();
        ssize_t count = sendmsg(sender, &message, 0);
        if (count > 0) continue; // an ACK can free more room after the nonblocking send
        assert(count == -1 && errno == EAGAIN);
        check_elapsed(start);
        break;
    }
}

static void check_tcp(void) {
    struct sockaddr_in address;
    int listener = bind_loopback(SOCK_STREAM, &address);
    const int buf_size = 4096;
    assert(setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &buf_size, sizeof(buf_size)) == 0);
    assert(listen(listener, 1) == 0);
    set_timeout(listener, SO_RCVTIMEO, 0, 80000);
    int64_t start = now_ms();
    assert(accept(listener, NULL, NULL) == -1 && errno == EAGAIN);
    check_elapsed(start);

    int sender = socket(AF_INET, SOCK_STREAM, 0);
    assert(sender >= 0 && connect(sender, (struct sockaddr *)&address, sizeof(address)) == 0);
    int receiver = accept(listener, NULL, NULL);
    assert(receiver >= 0);
    check_timeout(receiver, SO_RCVTIMEO, 0, 80000);
    assert(close(listener) == 0);
    check_options(receiver);
    check_receive(receiver);
    check_interruption(receiver);

    set_timeout(receiver, SO_RCVTIMEO, 0, 80000);
    assert(send(sender, "ab", 2, 0) == 2);
    char bytes[4];
    start = now_ms();
    assert(recv(receiver, bytes, sizeof(bytes), MSG_WAITALL) == 2 && bytes[0] == 'a' && bytes[1] == 'b');
    check_elapsed(start);
    check_send(sender, 16384);
    assert(close(receiver) == 0 && close(sender) == 0);
}

static void check_unix_accept(void) {
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = "\0vmia-unix-timeout"};
    socklen_t size = offsetof(struct sockaddr_un, sun_path) + sizeof("\0vmia-unix-timeout") - 1;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(listener >= 0);
    assert(bind(listener, (struct sockaddr *)&address, size) == 0);
    assert(listen(listener, 1) == 0);
    set_timeout(listener, SO_RCVTIMEO, 0, 80000);
    int64_t start = now_ms();
    assert(accept(listener, NULL, NULL) == -1 && errno == EAGAIN);
    check_elapsed(start);
    int sender = socket(AF_UNIX, SOCK_STREAM, 0);
    assert(sender >= 0 && connect(sender, (struct sockaddr *)&address, size) == 0);
    int receiver = accept(listener, NULL, NULL);
    assert(receiver >= 0);
    check_timeout(receiver, SO_RCVTIMEO, 0, 0);
    assert(close(listener) == 0 && close(sender) == 0 && close(receiver) == 0);
}

static void check_batch_signal(int sender, int receiver, int timed) {
    struct sigaction action = {.sa_handler = caught_signal, .sa_flags = SA_RESTART};
    assert(sigemptyset(&action.sa_mask) == 0 && sigaction(SIGUSR1, &action, NULL) == 0);
    set_timeout(receiver, SO_RCVTIMEO, timed ? 1 : 0, 0);
    interruptions = 0;
    pid_t parent = getpid();
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        const struct timespec delay = {.tv_nsec = 100000000L};
        if (nanosleep(&delay, NULL) || kill(parent, SIGUSR1)) _exit(1);
        if (!timed && (nanosleep(&delay, NULL) || send(sender, "x", 1, 0) != 1)) _exit(1);
        _exit(0);
    }

    char byte;
    struct iovec iov = {&byte, 1};
    struct mmsghdr batch = {.msg_hdr = {.msg_iov = &iov, .msg_iovlen = 1}};
    int result = recvmmsg(receiver, &batch, 1, 0, NULL);
    if (timed) assert(result == -1 && errno == EINTR);
    else assert(result == 1 && batch.msg_len == 1 && byte == 'x');
    assert(interruptions == 1);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

static void check_unix(void) {
    const int types[] = {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET};
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        int pair[2];
        assert(socketpair(AF_UNIX, types[i], 0, pair) == 0);
        check_options(pair[1]);
        check_receive(pair[1]);
        assert(send(pair[0], "a", 1, 0) == 1);
        char byte;
        assert(read(pair[1], &byte, 1) == 1 && byte == 'a');
        if (types[i] == SOCK_STREAM) {
            check_batch_signal(pair[0], pair[1], 1);
            check_batch_signal(pair[0], pair[1], 0);
        }
        check_send(pair[0], 256);
        assert(close(pair[0]) == 0 && close(pair[1]) == 0);
    }
    check_unix_accept();
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "unix")) {
        check_unix();
        puts("AF_UNIX socket deadlines preserve immediate attempts, wait budgets and signal restarts");
        return 0;
    }
    assert(argc == 1);
    struct sockaddr_in address;
    int datagram = bind_loopback(SOCK_DGRAM, &address);
    check_timeout(datagram, SO_RCVTIMEO, 0, 0);
    check_options(datagram);
    check_receive(datagram);
    assert(close(datagram) == 0);
    check_tcp();
    puts("INET socket deadlines cover receive, send, accept and signal interruption");
}
