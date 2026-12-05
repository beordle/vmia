#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/syscall.h>
#include <unistd.h>

// On 64-bit musl sendmmsg uses repeated sendmsg calls, so exercise the Linux syscall directly.
static int batch_send(int fd, struct mmsghdr *messages, unsigned count, unsigned flags) {
    return (int)syscall(SYS_sendmmsg, fd, messages, count, flags);
}

static void inet_pair(int type, int pair[2]) {
    int bound = socket(AF_INET, type, 0);
    assert(bound >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    assert(bind(bound, (struct sockaddr *)&address, size) == 0);
    assert(getsockname(bound, (struct sockaddr *)&address, &size) == 0 && address.sin_port);
    if (type == SOCK_STREAM) assert(listen(bound, 1) == 0);
    pair[0] = socket(AF_INET, type, 0);
    assert(pair[0] >= 0 && connect(pair[0], (struct sockaddr *)&address, size) == 0);
    if (type == SOCK_STREAM) {
        pair[1] = accept(bound, NULL, NULL);
        assert(pair[1] >= 0 && close(bound) == 0);
    } else {
        pair[1] = bound;
    }
}

static void check_entries(const int pair[2], int stream) {
    char payload[] = "abcdefghi";
    struct iovec first[2] = {{payload, 1}, {payload + 1, 2}};
    struct iovec second = {payload + 3, 6};
    struct mmsghdr messages[3] = {
        {.msg_hdr = {.msg_iov = first, .msg_iovlen = 2}, .msg_len = 99},
        {.msg_hdr = {.msg_iov = &second, .msg_iovlen = 1}, .msg_len = 99},
        {.msg_hdr = {.msg_iov = &second, .msg_iovlen = 1}, .msg_len = 99},
    };
    assert(batch_send(pair[0], NULL, 0, 0) == 0);
    assert(batch_send(-1, NULL, 0, 0) == -1 && errno == EBADF);
    assert(batch_send(-1, NULL, 0, UINT32_C(0x80000000)) == -1 && errno == EINVAL);
    assert(batch_send(pair[0], messages, 2, 0) == 2);
    assert(messages[0].msg_len == 3 && messages[1].msg_len == 6 && messages[2].msg_len == 99);
    char received[9];
    if (stream) {
        assert(recv(pair[1], received, sizeof(received), MSG_WAITALL) == (ssize_t)sizeof(received));
    } else {
        assert(recv(pair[1], received, sizeof(received), 0) == 3);
        assert(recv(pair[1], received + 3, 6, 0) == 6);
    }
    assert(memcmp(received, payload, sizeof(received)) == 0);

    messages[1].msg_hdr.msg_iov = NULL;
    messages[1].msg_len = 99;
    assert(batch_send(pair[0], messages, 3, MSG_DONTWAIT) == 1);
    assert(messages[0].msg_len == 3 && messages[1].msg_len == 99 && messages[2].msg_len == 99);
    assert(recv(pair[1], received, sizeof(received), 0) == 3 && memcmp(received, payload, 3) == 0);
    assert(recv(pair[1], received, sizeof(received), MSG_DONTWAIT) == -1 && errno == EAGAIN);
    assert(batch_send(pair[0], messages + 1, 1, 0) == -1 && errno == EFAULT);
    int pending = -1;
    socklen_t length = sizeof(pending);
    assert(getsockopt(pair[0], SOL_SOCKET, SO_ERROR, &pending, &length) == 0 && pending == 0);
}

static void check_writeback(const int pair[2]) {
    size_t page = (size_t)sysconf(_SC_PAGESIZE);
    struct mmsghdr *message = mmap(NULL, page, PROT_READ | PROT_WRITE, MAP_ANONYMOUS | MAP_PRIVATE, -1, 0);
    assert(message != MAP_FAILED);
    char byte = 'a';
    struct iovec iov = {&byte, 1};
    *message = (struct mmsghdr){.msg_hdr = {.msg_iov = &iov, .msg_iovlen = 1}, .msg_len = 99};
    assert(mprotect(message, page, PROT_READ) == 0);
    assert(batch_send(pair[0], message, 1, 0) == -1 && errno == EFAULT);
    assert(message->msg_len == 99);
    assert(recv(pair[1], &byte, 1, 0) == 1 && byte == 'a');
    assert(munmap(message, page) == 0);
}

static void check_cap(const int pair[2]) {
    enum { LIMIT = 1024 };
    struct mmsghdr messages[LIMIT + 1];
    char byte = 'b';
    struct iovec iov = {&byte, 1};
    for (unsigned i = 0; i < LIMIT + 1; ++i)
        messages[i] = (struct mmsghdr){.msg_hdr = {.msg_iov = &iov, .msg_iovlen = 1}, .msg_len = 99};
    assert(batch_send(pair[0], messages, LIMIT + 1, 0) == LIMIT);
    for (unsigned i = 0; i < LIMIT; ++i) assert(messages[i].msg_len == 1);
    assert(messages[LIMIT].msg_len == 99);
    char received[LIMIT];
    assert(recv(pair[1], received, sizeof(received), MSG_WAITALL) == LIMIT);
    assert(recv(pair[1], &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

static void check_short_stream_send(const int pair[2]) {
    const int buffer_size = 4096;
    assert(setsockopt(pair[0], SOL_SOCKET, SO_SNDBUF, &buffer_size, sizeof(buffer_size)) == 0);
    assert(setsockopt(pair[1], SOL_SOCKET, SO_RCVBUF, &buffer_size, sizeof(buffer_size)) == 0);
    const size_t big = 2 * 1024 * 1024;
    char *data = calloc(big, 1);
    assert(data);
    struct iovec iov[2] = {{data, big}, {data, 1}};
    struct mmsghdr messages[2] = {
        {.msg_hdr = {.msg_iov = &iov[0], .msg_iovlen = 1}, .msg_len = 99},
        {.msg_hdr = {.msg_iov = &iov[1], .msg_iovlen = 1}, .msg_len = 99},
    };
    assert(batch_send(pair[0], messages, 2, MSG_DONTWAIT) == 1);
    assert(messages[0].msg_len > 0 && messages[0].msg_len < big && messages[1].msg_len == 99);
    free(data);
}

static void check_rights(const int pair[2]) {
    int descriptors[2];
    assert(pipe(descriptors) == 0);
    union {
        struct cmsghdr aligned;
        unsigned char bytes[CMSG_SPACE(sizeof(int))];
    } control = {0};
    char bytes[] = "ab";
    struct iovec iov[2] = {{bytes, 1}, {bytes + 1, 1}};
    struct mmsghdr messages[2] = {
        {.msg_hdr = {.msg_iov = &iov[0], .msg_iovlen = 1}},
        {.msg_hdr = {.msg_iov = &iov[1], .msg_iovlen = 1,
                     .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)}},
    };
    struct cmsghdr *header = CMSG_FIRSTHDR(&messages[1].msg_hdr);
    assert(header);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(header), &descriptors[0], sizeof(int));
    assert(batch_send(pair[0], messages, 2, 0) == 2);
    assert(messages[0].msg_len == 1 && messages[1].msg_len == 1 && close(descriptors[0]) == 0);
    assert(recv(pair[1], bytes, 1, 0) == 1 && bytes[0] == 'a');
    memset(control.bytes, 0, sizeof(control.bytes));
    assert(recvmsg(pair[1], &messages[1].msg_hdr, MSG_CMSG_CLOEXEC) == 1 && bytes[1] == 'b');
    header = CMSG_FIRSTHDR(&messages[1].msg_hdr);
    assert(header && header->cmsg_type == SCM_RIGHTS && header->cmsg_level == SOL_SOCKET);
    assert(header->cmsg_len == CMSG_LEN(sizeof(int)));
    int received;
    memcpy(&received, CMSG_DATA(header), sizeof(received));
    assert(fcntl(received, F_GETFD) == FD_CLOEXEC);
    assert(write(descriptors[1], "x", 1) == 1 && read(received, bytes, 1) == 1 && bytes[0] == 'x');
    assert(close(received) == 0 && close(descriptors[1]) == 0);
}

int main(void) {
    int fd = open("/dev/null", O_WRONLY);
    assert(fd >= 0);
    int result = batch_send(fd, NULL, 0, 0);
    if (result != -1 || errno != ENOTSOCK) fprintf(stderr, "sendmmsg on a file: result=%d errno=%d\n", result, errno);
    assert(result == -1 && errno == ENOTSOCK && close(fd) == 0);

    const int types[] = {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET, SOCK_STREAM, SOCK_DGRAM};
    for (unsigned i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        int pair[2];
        if (i < 3) assert(socketpair(AF_UNIX, types[i], 0, pair) == 0);
        else inet_pair(types[i], pair);
        check_entries(pair, types[i] == SOCK_STREAM);
        if (i == 1) {
            check_writeback(pair);
            check_rights(pair);
        }
        if (i == 3) {
            check_cap(pair);
            check_short_stream_send(pair);
        }
        assert(close(pair[0]) == 0 && close(pair[1]) == 0);
    }
    puts("sendmmsg preserves message counts, partial sends and descriptor delivery");
}
