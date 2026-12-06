#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void tcp_pair(int pair[2]) {
    int listener = socket(AF_INET, SOCK_STREAM, 0);
    assert(listener >= 0);
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(address);
    assert(bind(listener, (struct sockaddr *)&address, size) == 0);
    assert(listen(listener, 1) == 0);
    assert(getsockname(listener, (struct sockaddr *)&address, &size) == 0 && address.sin_port);
    pair[0] = socket(AF_INET, SOCK_STREAM, 0);
    assert(pair[0] >= 0);
    assert(connect(pair[0], (struct sockaddr *)&address, size) == 0);
    pair[1] = accept(listener, NULL, NULL);
    assert(pair[1] >= 0);
    assert(close(listener) == 0);
}

static void check_single_message(int sender, int receiver) {
    char first[] = "abc", second[] = "def";
    struct iovec output[2] = {{first, 3}, {second, 3}};
    struct msghdr send_header = {.msg_iov = output, .msg_iovlen = 2};
    assert(sendmsg(sender, &send_header, 0) == 6);

    char bytes[2][4] = {{0}};
    struct iovec input[2] = {{bytes[0], 2}, {bytes[1], 4}};
    struct sockaddr_storage name = {0};
    unsigned char control[64] = {0};
    struct msghdr receive_header = {.msg_iov = input, .msg_iovlen = 2, .msg_name = &name,
                                    .msg_namelen = sizeof(name), .msg_control = control,
                                    .msg_controllen = sizeof(control), .msg_flags = -1};
    assert(recvmsg(receiver, &receive_header, MSG_PEEK) == 6);
    assert(memcmp(bytes[0], "ab", 2) == 0 && memcmp(bytes[1], "cdef", 4) == 0);
    assert(input[0].iov_base == bytes[0] && input[0].iov_len == 2 && input[1].iov_len == 4);
    assert(receive_header.msg_namelen == 0 && name.ss_family == 0);
    assert(receive_header.msg_controllen == 0 && receive_header.msg_flags == 0);

    memset(bytes, 0, sizeof(bytes));
    input[1].iov_len = 2;
    assert(recvmsg(receiver, &receive_header, MSG_TRUNC) == 4);
    const char empty[sizeof(bytes)] = {0};
    assert(memcmp(bytes, empty, sizeof(bytes)) == 0);
    input[1].iov_len = 4;
    assert(recvmsg(receiver, &receive_header, 0) == 2 && memcmp(bytes[0], "ef", 2) == 0);
    receive_header.msg_flags = -1;
    assert(recvmsg(receiver, &receive_header, MSG_DONTWAIT) == -1 && errno == EAGAIN);
    assert(receive_header.msg_flags == -1);
}

static void check_batch(int sender, int receiver) {
    char data[2][2];
    struct iovec vectors[2] = {{data[0], 2}, {data[1], 2}};
    struct mmsghdr messages[2] = {
        {.msg_hdr = {.msg_iov = &vectors[0], .msg_iovlen = 1}},
        {.msg_hdr = {.msg_iov = &vectors[1], .msg_iovlen = 1}, .msg_len = 99},
    };
    assert(send(sender, "ab", 2, 0) == 2);
    assert(recvmmsg(receiver, messages, 2, MSG_WAITFORONE, NULL) == 1);
    assert(messages[0].msg_len == 2 && messages[1].msg_len == 99 && memcmp(data[0], "ab", 2) == 0);

    assert(send(sender, "cdef", 4, 0) == 4);
    assert(recvmmsg(receiver, messages, 2, MSG_WAITFORONE, NULL) == 2);
    assert(messages[0].msg_len == 2 && messages[1].msg_len == 2 && memcmp(data, "cdef", 4) == 0);

    assert(send(sender, "ghij", 4, 0) == 4);
    messages[1].msg_hdr.msg_iov = NULL;
    assert(recvmmsg(receiver, messages, 2, 0, NULL) == 1);
    assert(messages[0].msg_len == 2 && memcmp(data[0], "gh", 2) == 0);
    assert(recv(receiver, data[0], 2, MSG_DONTWAIT) == 2 && memcmp(data[0], "ij", 2) == 0);
    assert(recv(receiver, data[0], 2, MSG_DONTWAIT) == -1 && errno == EFAULT);
    assert(recv(receiver, data[0], 2, MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

static void check_half_close(int sender, int receiver) {
    assert(send(sender, "x", 1, 0) == 1);
    pid_t child = fork();
    assert(child >= 0);
    if (!child) {
        const struct timespec delay = {.tv_nsec = 100000000L};
        if (nanosleep(&delay, NULL) || send(sender, "yz", 2, 0) != 2 || shutdown(sender, SHUT_WR)) _exit(1);
        _exit(0);
    }
    char data[4];
    struct iovec iov = {data, sizeof(data)};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
    assert(recvmsg(receiver, &message, MSG_WAITALL) == 3 && memcmp(data, "xyz", 3) == 0);
    struct mmsghdr batch[2] = {{.msg_hdr = message, .msg_len = 9}, {.msg_hdr = message, .msg_len = 9}};
    assert(recvmmsg(receiver, batch, 2, 0, NULL) == 2);
    assert(batch[0].msg_len == 0 && batch[1].msg_len == 0);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
}

int main(void) {
    int pair[2];
    tcp_pair(pair);
    check_single_message(pair[0], pair[1]);
    check_batch(pair[0], pair[1]);
    check_half_close(pair[0], pair[1]);
    assert(close(pair[0]) == 0 && close(pair[1]) == 0);
    puts("TCP message I/O preserves vectors, short reads, pending errors and half-close");
}
