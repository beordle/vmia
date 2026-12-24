#include "ipc.h"
#include "control_message.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#ifdef __APPLE__
#include <time.h>
#endif
#include <unistd.h>

typedef union {
    struct cmsghdr alignment;
#ifdef __linux__
    unsigned char bytes[CMSG_SPACE(IPC_FD_LIMIT * sizeof(int)) + CMSG_SPACE(sizeof(struct ucred))];
#else
    unsigned char bytes[CMSG_SPACE(IPC_FD_LIMIT * sizeof(int))];
#endif
} Control;

ssize_t ipc_send_some(int socket, const void *data, size_t size, const int *fds, size_t count, int flags) {
    if (count > IPC_FD_LIMIT) { errno = EINVAL; return -1; }
    if (!count) {
        ssize_t sent;
        do { sent = send(socket, data, size, flags | MSG_NOSIGNAL); } while (sent < 0 && errno == EINTR);
        return sent;
    }
    struct iovec iov = {(void *)data, size};
    Control control = {0};
    struct msghdr message = {.msg_iov = &iov, .msg_iovlen = 1};
    message.msg_control = control.bytes;
    message.msg_controllen = CMSG_SPACE(count * sizeof(*fds));
    struct cmsghdr *header = (struct cmsghdr *)control.bytes;
    header->cmsg_level = SOL_SOCKET;
    header->cmsg_type = SCM_RIGHTS;
    header->cmsg_len = CMSG_LEN(count * sizeof(*fds));
    memcpy(CMSG_DATA(header), fds, count * sizeof(*fds));
    ssize_t sent;
    do { sent = sendmsg(socket, &message, flags | MSG_NOSIGNAL); } while (sent < 0 && errno == EINTR);
    return sent;
}

int ipc_send(int socket, const void *data, size_t size, const int *fds, size_t count, int flags) {
    ssize_t sent = ipc_send_some(socket, data, size, fds, count, flags);
    if (sent == (ssize_t)size) return 0;
    if (sent >= 0) errno = EIO;
    return -1;
}

static ssize_t receive(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count, int flags,
                       int *message_flags, int64_t *sender) {
    struct iovec iov = {data, size};
    Control control;
    struct msghdr message = {
        .msg_iov = &iov, .msg_iovlen = 1, .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes),
    };
    *count = 0;
    if (sender) *sender = -1;
    ssize_t received;
    do { received = recvmsg(socket, &message, flags); } while (received < 0 && errno == EINTR);
    if (received < 0) return received;
    *message_flags = message.msg_flags;
    for (struct cmsghdr *header = posix_control_first(&message); header; header = posix_control_next(&message, header)) {
#ifdef __linux__
        if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == SCM_CREDENTIALS &&
            header->cmsg_len >= CMSG_LEN(sizeof(struct ucred))) {
            struct ucred credentials;
            memcpy(&credentials, CMSG_DATA(header), sizeof(credentials));
            if (sender) *sender = credentials.pid;
            continue;
        }
#endif
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS || header->cmsg_len < CMSG_LEN(0))
            continue;
        size_t descriptors = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t index = 0; index < descriptors; ++index) {
            int fd;
            memcpy(&fd, CMSG_DATA(header) + index * sizeof(fd), sizeof(fd));
            if (*count >= capacity || fcntl(fd, F_SETFD, FD_CLOEXEC) < 0) {
                close(fd);
                *message_flags |= MSG_CTRUNC;
            } else {
                fds[(*count)++] = fd;
            }
        }
    }
    return received;
}

ssize_t ipc_receive_some(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count,
                         int flags, int *message_flags) {
    return receive(socket, data, size, fds, capacity, count, flags, message_flags, NULL);
}

ssize_t ipc_receive_from(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count, int flags,
                         int64_t *sender) {
    int message_flags = 0;
    ssize_t received = receive(socket, data, size, fds, capacity, count, flags, &message_flags, sender);
    if (received < 0 || !(message_flags & (MSG_TRUNC | MSG_CTRUNC))) return received;
    while (*count) close(fds[--*count]);
    errno = EIO;
    return -1;
}

ssize_t ipc_receive(int socket, void *data, size_t size, int *fds, size_t capacity, size_t *count, int flags) {
    return ipc_receive_from(socket, data, size, fds, capacity, count, flags, NULL);
}

int ipc_call_fds(int socket, const void *request, size_t request_size, const int *arguments,
                 size_t argument_count, void *response, size_t response_size, int *file) {
    *file = -1;
    if (argument_count >= IPC_FD_LIMIT) { errno = EINVAL; return -1; }
    int reply[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, reply)) return -1;
    int fds[IPC_FD_LIMIT] = {reply[1]};
    if (argument_count) memcpy(fds + 1, arguments, argument_count * sizeof(*arguments));
    int sent = ipc_send(socket, request, request_size, fds, argument_count + 1, 0);
#ifdef __APPLE__
    // A full AF_UNIX datagram peer queue can fail sendmsg with ENOBUFS even
    // on a blocking socket. Retry before closing the unsent reply endpoint.
    for (unsigned i = 0; sent < 0 && errno == ENOBUFS && i < 100; ++i) {
        struct timespec delay = {.tv_nsec = i < 10 ? 1000000 : 10000000};
        nanosleep(&delay, NULL);
        sent = ipc_send(socket, request, request_size, fds, argument_count + 1, 0);
    }
#endif
    int error = sent ? errno : 0;
    close(reply[1]);
    if (!error) {
        size_t count;
        ssize_t bytes = ipc_receive(reply[0], response, response_size, file, 1, &count, 0);
        if (bytes < 0) error = errno;
        while (!error && (size_t)bytes < response_size) {
            ssize_t more = read(reply[0], (char *)response + bytes, response_size - bytes);
            if (more < 0 && errno == EINTR) continue;
            if (more <= 0) error = more < 0 ? errno : EIO;
            else bytes += more;
        }
    }
    close(reply[0]);
    if (!error) return 0;
    if (*file >= 0) close(*file);
    *file = -1;
    errno = error;
    return -1;
}

int ipc_call(int socket, const void *request, size_t request_size, int argument,
             void *response, size_t response_size, int *file) {
    return ipc_call_fds(socket, request, request_size, &argument, argument >= 0,
                            response, response_size, file);
}
