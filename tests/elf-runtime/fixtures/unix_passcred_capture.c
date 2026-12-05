#define _GNU_SOURCE
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

static void require(int condition, const char *check) {
    if (!condition) {
        fprintf(stderr, "%s\n", check);
        exit(1);
    }
}

static void passcred(int fd, int enabled) {
    require(setsockopt(fd, SOL_SOCKET, SO_PASSCRED, &enabled, sizeof(enabled)) == 0, "set SO_PASSCRED");
}

static void receive(int fd, int flags, const char *expected, const struct ucred *credentials) {
    char bytes[2] = {0};
    union { struct cmsghdr aligned; unsigned char bytes[CMSG_SPACE(sizeof(struct ucred))]; } control;
    struct iovec data = {.iov_base = bytes, .iov_len = sizeof(bytes)};
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.bytes,
                         .msg_controllen = sizeof(control.bytes)};
    size_t length = strlen(expected);
    require(recvmsg(fd, &msg, flags) == (ssize_t)length && !memcmp(bytes, expected, length),
            "receive payload up to the credential boundary");
    struct cmsghdr *header = CMSG_FIRSTHDR(&msg);
    if (!credentials) {
        require(!header && !msg.msg_controllen && !(msg.msg_flags & MSG_CTRUNC), "no control message with SO_PASSCRED off");
        return;
    }
    require(header && header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS &&
            header->cmsg_len == CMSG_LEN(sizeof(*credentials)), "receive complete credential record");
    struct ucred actual;
    memcpy(&actual, CMSG_DATA(header), sizeof(actual));
    require(actual.pid == credentials->pid && actual.uid == credentials->uid && actual.gid == credentials->gid,
            "credentials match what was captured at send time");
}

static void send_claimed(int fd, const struct ucred *sender) {
    char byte = 'f';
    union { struct cmsghdr aligned; unsigned char bytes[CMSG_SPACE(sizeof(struct ucred))]; } control = {0};
    struct iovec data = {.iov_base = &byte, .iov_len = 1};
    struct msghdr msg = {.msg_iov = &data, .msg_iovlen = 1, .msg_control = control.bytes,
                         .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *header = CMSG_FIRSTHDR(&msg);
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_CREDENTIALS;
    header->cmsg_len = CMSG_LEN(sizeof(*sender));
    memcpy(CMSG_DATA(header), sender, sizeof(*sender));
    require(sendmsg(fd, &msg, 0) == 1, "send explicit credentials with both SO_PASSCRED options off");
}

static void check_pair(int type, const struct ucred *sender) {
    int pair[2];
    require(socketpair(AF_UNIX, type, 0, pair) == 0, "create AF_UNIX socketpair");
    struct timeval timeout = {.tv_sec = 1};
    require(setsockopt(pair[1], SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout)) == 0, "bound receive time");
    require(write(pair[0], "a", 1) == 1, "send before enabling receiver SO_PASSCRED");
    passcred(pair[1], 1);
    require(write(pair[0], "b", 1) == 1, "send after enabling receiver SO_PASSCRED");
    const struct ucred missing = {.pid = 0, .uid = 65534, .gid = 65534};
    receive(pair[1], MSG_PEEK | MSG_DONTWAIT, "a", &missing);
    receive(pair[1], MSG_WAITALL, "a", &missing);
    receive(pair[1], MSG_DONTWAIT, "b", sender);

    require(write(pair[0], "c", 1) == 1, "send while receiver SO_PASSCRED is enabled");
    passcred(pair[1], 0);
    require(write(pair[0], "d", 1) == 1, "send after disabling receiver SO_PASSCRED");
    if (type == SOCK_STREAM) receive(pair[1], MSG_WAITALL, "cd", NULL);
    else {
        receive(pair[1], MSG_DONTWAIT, "c", NULL);
        receive(pair[1], MSG_DONTWAIT, "d", NULL);
    }

    passcred(pair[0], 1);
    require(write(pair[0], "e", 1) == 1, "send with sender SO_PASSCRED only");
    passcred(pair[0], 0);
    send_claimed(pair[0], sender);
    passcred(pair[1], 1);
    if (type == SOCK_STREAM) receive(pair[1], MSG_DONTWAIT, "ef", sender);
    else {
        receive(pair[1], MSG_DONTWAIT, "e", sender);
        receive(pair[1], MSG_DONTWAIT, "f", sender);
    }
    close(pair[0]);
    close(pair[1]);
}

static void check_before_accept(const struct ucred *sender) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    int length = snprintf(address.sun_path + 1, sizeof(address.sun_path) - 1, "vmia-passcred-%ld", (long)getpid());
    require(length > 0 && (size_t)length < sizeof(address.sun_path) - 1, "encode listener address");
    const struct sockaddr *name = (const struct sockaddr *)&address;
    socklen_t size = offsetof(struct sockaddr_un, sun_path) + 1 + length;
    int listener = socket(AF_UNIX, SOCK_STREAM, 0), client = socket(AF_UNIX, SOCK_STREAM, 0);
    require(listener >= 0 && client >= 0 && bind(listener, name, size) == 0 && listen(listener, 1) == 0,
            "listen on abstract address without SO_PASSCRED");
    require(connect(client, name, size) == 0 && write(client, "g", 1) == 1, "send before accept");
    int accepted = accept(listener, NULL, NULL);
    require(accepted >= 0, "accept queued stream connection");
    passcred(accepted, 1);
    receive(accepted, MSG_DONTWAIT, "g", sender);
    close(accepted);
    close(client);
    close(listener);
}

int main(void) {
    const struct ucred sender = {.pid = getpid(), .uid = getuid(), .gid = getgid()};
    check_pair(SOCK_STREAM, &sender);
    check_pair(SOCK_DGRAM, &sender);
    check_pair(SOCK_SEQPACKET, &sender);
    check_before_accept(&sender);
    puts("AF_UNIX credentials follow send-time capture and stream receive boundaries");
    return 0;
}
