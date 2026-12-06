#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

#ifndef TCP_INQ
#define TCP_INQ 36
#endif

static void open_pair(int pair[2], int receive_buffer) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0 && pair[0] >= 0);
    if (receive_buffer)
        assert(setsockopt(listener, SOL_SOCKET, SO_RCVBUF, &receive_buffer, sizeof(receive_buffer)) == 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t length = sizeof(address);
    assert(bind(listener, (struct sockaddr *)&address, length) == 0 && listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &length) == 0);
    assert(connect(pair[0], (struct sockaddr *)&address, length) == 0);
    pair[1] = accept(listener, NULL, NULL);
    assert(pair[1] >= 0 && close(listener) == 0);
}

static int queued(int fd) {
    int bytes;
    assert(ioctl(fd, FIONREAD, &bytes) == 0);
    return bytes;
}

static void check_receive_message(int fd, void *protected) {
    int enabled = 1;
    assert(setsockopt(fd, IPPROTO_TCP, TCP_INQ, &enabled, sizeof(enabled)) == 0);
    struct iovec vectors[] = {{.iov_base = protected, .iov_len = 2}, {.iov_base = NULL, .iov_len = 2}};
    union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control;
    struct msghdr message = {.msg_iov = vectors, .msg_iovlen = 2, .msg_control = control.bytes,
                             .msg_controllen = sizeof(control.bytes)};
    assert(recvmsg(fd, &message, MSG_TRUNC | MSG_CTRUNC | MSG_DONTWAIT) == 4);
    assert(message.msg_flags == 0 && message.msg_controllen == sizeof(control.bytes));
    struct cmsghdr *header = CMSG_FIRSTHDR(&message);
    assert(header && header->cmsg_level == IPPROTO_TCP && header->cmsg_type == TCP_INQ);
    assert(header->cmsg_len == CMSG_LEN(sizeof(int)));
    int remaining;
    memcpy(&remaining, CMSG_DATA(header), sizeof(remaining));
    assert(remaining == 3 && queued(fd) == remaining);
    message.msg_iovlen = 1;
    vectors[0].iov_len = 1;
    message.msg_control = NULL;
    message.msg_controllen = 0;
    assert(recvmsg(fd, &message, MSG_TRUNC | MSG_DONTWAIT) == 1);
    assert(message.msg_flags == MSG_CTRUNC && queued(fd) == 2);
}

static void send_bytes(int fd, size_t size) {
    static const char bytes[128 << 10];
    while (size) {
        size_t span = size < sizeof(bytes) ? size : sizeof(bytes);
        ssize_t sent = send(fd, bytes, span, 0);
        assert(sent > 0);
        size -= (size_t)sent;
    }
}

static void check_large_receive(void) {
    enum { large = 128 << 10, queued_bytes = 160 << 10, buffer_size = 512 << 10 };
    int pair[2];
    open_pair(pair, buffer_size);
    assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &(int){buffer_size}, sizeof(int)) == 0);
    assert(setsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &(int){buffer_size}, sizeof(int)) == 0);

    send_bytes(pair[0], queued_bytes);
    for (int retries = 0; retries < 100 && queued(pair[1]) < queued_bytes; ++retries) usleep(10000);
    assert(queued(pair[1]) == queued_bytes);
    assert(recv(pair[1], NULL, 1U << 30, MSG_TRUNC | MSG_PEEK | MSG_DONTWAIT) == queued_bytes);
    assert(queued(pair[1]) == queued_bytes);
    struct iovec vectors[] = {{.iov_base = NULL, .iov_len = (64 << 10) + 17},
                              {.iov_base = NULL, .iov_len = (64 << 10) - 17}};
    struct msghdr message = {.msg_iov = vectors, .msg_iovlen = 2};
    assert(recvmsg(pair[1], &message, MSG_TRUNC | MSG_DONTWAIT) == large);
    assert(message.msg_flags == 0 && queued(pair[1]) == queued_bytes - large);
    assert(recv(pair[1], NULL, 1U << 30, MSG_TRUNC | MSG_DONTWAIT) == queued_bytes - large);
    assert(recv(pair[1], NULL, large, MSG_TRUNC | MSG_DONTWAIT) == -1 && errno == EAGAIN);

    enum { first = 72 << 10 };
    send_bytes(pair[0], first);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        assert(close(pair[1]) == 0);
        usleep(50000);
        send_bytes(pair[0], large - first);
        assert(shutdown(pair[0], SHUT_WR) == 0);
        _exit(0);
    }
    assert(close(pair[0]) == 0);
    assert(recv(pair[1], NULL, queued_bytes, MSG_TRUNC | MSG_PEEK | MSG_WAITALL) == large);
    assert(queued(pair[1]) == large);
    assert(recv(pair[1], NULL, queued_bytes, MSG_TRUNC | MSG_WAITALL) == large);
    assert(recv(pair[1], NULL, 1, MSG_TRUNC) == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(close(pair[1]) == 0);
    puts("TCP MSG_TRUNC crosses staging windows and preserves large peek and short WAITALL");
}

int main(int argc, char **argv) {
    if (argc == 2 && !strcmp(argv[1], "large")) {
        check_large_receive();
        return 0;
    }
    assert(argc == 1);
    int pair[2];
    open_pair(pair, 0);
    long page = sysconf(_SC_PAGESIZE);
    assert(page > 0);
    void *protected = mmap(NULL, (size_t)page, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    assert(protected != MAP_FAILED);
    assert(recv(pair[1], NULL, 0, MSG_TRUNC | MSG_DONTWAIT) == -1 && errno == EAGAIN);

    assert(send(pair[0], "abcdefghijkl", 12, 0) == 12);
    struct pollfd ready = {.fd = pair[1], .events = POLLIN};
    assert(poll(&ready, 1, 2000) == 1 && (ready.revents & POLLIN));
    assert(recv(pair[1], NULL, 0, MSG_TRUNC | MSG_DONTWAIT) == 0 && queued(pair[1]) == 12);
    assert(recv(pair[1], (void *)UINTPTR_MAX, 1, MSG_TRUNC | MSG_DONTWAIT) == -1 && errno == EFAULT);

    char bytes[4] = "???";
    assert(recv(pair[1], bytes, 3, MSG_TRUNC | MSG_PEEK | MSG_DONTWAIT) == 3);
    assert(!memcmp(bytes, "???", 4) && queued(pair[1]) == 12);
    assert(recv(pair[1], bytes, 2, MSG_CTRUNC | MSG_DONTWAIT) == 2 && !memcmp(bytes, "ab", 2));
    assert(recv(pair[1], protected, 3, MSG_TRUNC | MSG_CTRUNC | MSG_DONTWAIT) == 3 && queued(pair[1]) == 7);
    check_receive_message(pair[1], protected);
    assert(recv(pair[1], bytes, 2, MSG_DONTWAIT) == 2 && !memcmp(bytes, "kl", 2));
    assert(recv(pair[1], NULL, 1, MSG_TRUNC | MSG_DONTWAIT) == -1 && errno == EAGAIN);

    assert(write(pair[0], "xy", 2) == 2 && shutdown(pair[0], SHUT_WR) == 0);
    assert(recv(pair[1], NULL, 8, MSG_TRUNC | MSG_WAITALL) == 2);
    assert(recv(pair[1], NULL, 1, MSG_TRUNC) == 0);
    assert(munmap(protected, (size_t)page) == 0);
    assert(close(pair[0]) == 0 && close(pair[1]) == 0);
    puts("TCP MSG_TRUNC counts bytes without copying and preserves peek, TCP_INQ and EOF");
    return 0;
}
