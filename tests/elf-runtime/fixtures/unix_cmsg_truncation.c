#define _GNU_SOURCE
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

static void require(int condition, const char *check, size_t capacity) {
    if (!condition) {
        fprintf(stderr, "%s (control capacity %zu)\n", check, capacity);
        exit(1);
    }
}

static void send_message(int fd, int passed_fd, size_t data_length, size_t capacity) {
    char byte = 'x';
    struct iovec data = {.iov_base = &byte, .iov_len = data_length};
    union { struct cmsghdr aligned; unsigned char bytes[CMSG_SPACE(sizeof(int))]; } control = {0};
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1};
    if (passed_fd >= 0) {
        msg.msg_control = control.bytes;
        msg.msg_controllen = sizeof(control.bytes);
        struct cmsghdr *header = CMSG_FIRSTHDR(&msg);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), &passed_fd, sizeof(passed_fd));
    }
    require(sendmsg(fd, &msg, 0) == (ssize_t)data_length, "send payload and optional right", capacity);
}

static int receive(int fd, size_t capacity, size_t data_length, int no_control, int with_right) {
    const size_t header_size = CMSG_LEN(0), cred_size = CMSG_LEN(sizeof(struct ucred));
    const size_t cred_space = CMSG_SPACE(sizeof(struct ucred)), right_size = CMSG_LEN(sizeof(int));
    int creds_fit = !no_control && capacity >= header_size;
    int right_fits = with_right && !no_control && capacity >= cred_space + right_size;
    size_t expected_length = capacity < cred_size ? capacity : cred_size;
    size_t expected_space = creds_fit ? (capacity < cred_space ? capacity : cred_space) : 0;
    if (right_fits) {
        size_t remaining = capacity - expected_space;
        expected_space += remaining < CMSG_SPACE(sizeof(int)) ? remaining : CMSG_SPACE(sizeof(int));
    }

    char byte = 0;
    struct iovec data = {.iov_base = &byte, .iov_len = sizeof(byte)};
    union { struct cmsghdr aligned; unsigned char bytes[64]; } control;
    memset(control.bytes, 0xa5, sizeof(control.bytes));
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1, .msg_controllen = capacity,
                         .msg_control = no_control ? NULL : control.bytes};
    require(recvmsg(fd, &msg, 0) == (ssize_t)data_length && (!data_length || byte == 'x'),
            "receive payload", capacity);
    int truncated = !creds_fit || capacity < cred_size || (with_right && !right_fits);
    require((msg.msg_flags & MSG_CTRUNC) == (truncated ? MSG_CTRUNC : 0), "ancillary truncation flag", capacity);
    require(msg.msg_controllen == expected_space, "aligned output length", capacity);
    for (size_t i = capacity; i < sizeof(control.bytes); ++i)
        require(control.bytes[i] == 0xa5, "guard outside control buffer", capacity);

    struct cmsghdr *header = no_control ? NULL : CMSG_FIRSTHDR(&msg);
    require((header != NULL) == creds_fit, "credential header presence", capacity);
    if (!header) return -1;
    require(header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS &&
            header->cmsg_len == expected_length, "credential header records bytes copied", capacity);
    struct ucred want = {.pid = getpid(), .uid = getuid(), .gid = getgid()};
    require(!memcmp(CMSG_DATA(header), &want, expected_length - header_size), "credential payload prefix", capacity);
    int received_fd = -1;
    if (right_fits) {
        header = (struct cmsghdr *)(control.bytes + cred_space);
        require(header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_RIGHTS &&
                header->cmsg_len == right_size, "file descriptor record", capacity);
        memcpy(&received_fd, CMSG_DATA(header), sizeof(received_fd));
        require(received_fd >= 0, "valid received descriptor", capacity);
    }
    return received_fd;
}

static void check_right(const int pair[2], size_t capacity, int expected) {
    int lifetime[2];
    require(socketpair(AF_UNIX, SOCK_STREAM | SOCK_NONBLOCK, 0, lifetime) == 0, "create socket right", capacity);
    send_message(pair[0], lifetime[1], 1, capacity);
    close(lifetime[1]);
    int received_fd = receive(pair[1], capacity, 1, 0, 1);
    require((received_fd >= 0) == expected, "right installation matches available bytes", capacity);
    if (received_fd >= 0) {
        require(send(received_fd, "y", 1, 0) == 1, "received socket retains peer", capacity);
        char got;
        require(recv(lifetime[0], &got, 1, 0) == 1 && got == 'y', "read from retained peer", capacity);
        close(received_fd);
    }
    char got;
    require(recv(lifetime[0], &got, 1, 0) == 0, "discarded or closed right releases its peer", capacity);
    close(lifetime[0]);
}

int main(void) {
    const int types[] = {SOCK_STREAM, SOCK_DGRAM, SOCK_SEQPACKET};
    const size_t capacities[] = {0, CMSG_LEN(0) - 1, CMSG_LEN(0), CMSG_LEN(sizeof(pid_t)),
                                 CMSG_LEN(sizeof(struct ucred)) - 1, CMSG_LEN(sizeof(struct ucred)),
                                 CMSG_SPACE(sizeof(struct ucred)) - 1, CMSG_SPACE(sizeof(struct ucred)), 64};
    const size_t right_room = CMSG_SPACE(sizeof(struct ucred)) + CMSG_LEN(sizeof(int));
    for (size_t i = 0; i < sizeof(types) / sizeof(types[0]); ++i) {
        int pair[2], enabled = 1;
        require(socketpair(AF_UNIX, types[i] | SOCK_NONBLOCK, 0, pair) == 0, "create channel", 0);
        require(setsockopt(pair[1], SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)) == 0, "enable SO_PASSCRED", 0);
        for (size_t j = 0; j < sizeof(capacities) / sizeof(capacities[0]); ++j) {
            send_message(pair[0], -1, 1, capacities[j]);
            receive(pair[1], capacities[j], 1, 0, 0);
        }
        send_message(pair[0], -1, 1, 64);
        receive(pair[1], 64, 1, 1, 0);
        if (types[i] != SOCK_STREAM) {
            send_message(pair[0], -1, 0, 64);
            receive(pair[1], 64, 0, 0, 0);
        }
        check_right(pair, right_room - 1, 0);
        check_right(pair, right_room, 1);
        close(pair[0]);
        close(pair[1]);
    }
    puts("AF_UNIX credential truncation preserves copied lengths, alignment and SCM_RIGHTS lifetime");
    return 0;
}
