#define _GNU_SOURCE
#undef NDEBUG
#include <assert.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

static int bind_loopback(struct sockaddr_in *address) {
    int fd = socket(AF_INET, SOCK_DGRAM, 0);
    assert(fd >= 0);
    *address = (struct sockaddr_in){.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    socklen_t size = sizeof(*address);
    assert(bind(fd, (struct sockaddr *)address, size) == 0);
    assert(getsockname(fd, (struct sockaddr *)address, &size) == 0);
    assert(size == sizeof(*address) && address->sin_port);
    return fd;
}

static void queue(int sender, const struct sockaddr_in *address, const char *data) {
    size_t size = strlen(data);
    assert(sendto(sender, data, size, 0, (const struct sockaddr *)address, sizeof(*address)) == (ssize_t)size);
}

static int socket_error(int fd) {
    int value;
    socklen_t size = sizeof(value);
    assert(getsockopt(fd, SOL_SOCKET, SO_ERROR, &value, &size) == 0 && size == sizeof(value));
    return value;
}

int main(void) {
    struct sockaddr_in sender_name, receiver_name;
    int sender = bind_loopback(&sender_name);
    int receiver = bind_loopback(&receiver_name);
    char data[2][3];
    struct iovec first[2] = {{data[0], 1}, {data[0] + 1, 2}};
    struct iovec second = {data[1], sizeof(data[1])};
    struct sockaddr_in sources[2];
    struct mmsghdr entries[2] = {
        {.msg_hdr = {.msg_iov = first, .msg_iovlen = 2, .msg_name = &sources[0],
                     .msg_namelen = sizeof(sources[0])}},
        {.msg_hdr = {.msg_iov = &second, .msg_iovlen = 1, .msg_name = &sources[1],
                     .msg_namelen = sizeof(sources[1])}},
    };
    queue(sender, &receiver_name, "abc");
    queue(sender, &receiver_name, "defghi");
    assert(recvmmsg(receiver, entries, 2, MSG_TRUNC, NULL) == 2);
    assert(entries[0].msg_len == 3 && entries[0].msg_hdr.msg_flags == 0);
    assert(entries[1].msg_len == 6 && entries[1].msg_hdr.msg_flags == MSG_TRUNC);
    assert(memcmp(data, "abcdef", sizeof(data)) == 0);
    for (unsigned index = 0; index < 2; ++index) {
        assert(entries[index].msg_hdr.msg_namelen == sizeof(sources[index]));
        assert(sources[index].sin_family == AF_INET && sources[index].sin_port == sender_name.sin_port);
        assert(sources[index].sin_addr.s_addr == sender_name.sin_addr.s_addr);
    }

    entries[1].msg_hdr.msg_iov = NULL;
    queue(sender, &receiver_name, "one");
    queue(sender, &receiver_name, "two");
    assert(recvmmsg(receiver, entries, 2, 0, NULL) == 1);
    assert(entries[0].msg_len == 3 && memcmp(data[0], "one", 3) == 0);
    struct pollfd watched = {.fd = receiver};
    assert(poll(&watched, 1, 0) == 1 && (watched.revents & POLLERR));

    pid_t child = fork();
    assert(child >= 0);
    if (!child) _exit(socket_error(receiver) == EFAULT ? 0 : 1);
    int status;
    assert(waitpid(child, &status, 0) == child && WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(socket_error(receiver) == 0);
    assert(poll(&watched, 1, 0) == 0);
    assert(recv(receiver, data[0], 3, MSG_DONTWAIT) == 3 && memcmp(data[0], "two", 3) == 0);

    queue(sender, &receiver_name, "red");
    queue(sender, &receiver_name, "sky");
    assert(recvmmsg(receiver, entries, 2, 0, NULL) == 1);
    assert(recv(receiver, data[0], 3, MSG_DONTWAIT) == -1 && errno == EFAULT);
    assert(socket_error(receiver) == 0);
    assert(recv(receiver, data[0], 3, MSG_DONTWAIT) == 3 && memcmp(data[0], "sky", 3) == 0);
    assert(close(sender) == 0 && close(receiver) == 0);
    puts("UDP recvmmsg preserves sender addresses, truncation and shared pending errors");
}
