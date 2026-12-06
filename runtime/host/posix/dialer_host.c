// The broker's dials on a POSIX host (dialer_host.h).

#include "dialer_host.h"
#include "core/errno_map.h"

#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

enum { GUEST_AF_INET6 = 10 };

static int host_family(unsigned family) { return family == GUEST_AF_INET6 ? AF_INET6 : AF_INET; }

static int dial_open(void *context, unsigned family, uintptr_t *out) {
    (void)context;
    int fd = socket(host_family(family), SOCK_STREAM, 0);
    if (fd < 0) return -linux_errno_from_posix(errno);
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) < 0 || fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK) < 0) {
        int error = -linux_errno_from_posix(errno);
        close(fd);
        return error;
    }
#ifdef SO_NOSIGPIPE
    int on = 1;
    setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
    *out = (uintptr_t)fd;
    return 0;
}

static int dial_connect(void *context, uintptr_t socket, unsigned family, const KernelNetEndpoint *server) {
    (void)context;
    struct sockaddr_storage address;
    memset(&address, 0, sizeof(address));
    socklen_t size;
    if (family != GUEST_AF_INET6) {
        if (server->family != KERNEL_NET_INET) return -LINUX_EAFNOSUPPORT;
        struct sockaddr_in *in = (void *)&address;
        in->sin_family = AF_INET;
        in->sin_port = htons(server->port);
        memcpy(&in->sin_addr, server->address, 4);
        size = sizeof(*in);
    } else {
        struct sockaddr_in6 *in = (void *)&address;
        in->sin6_family = AF_INET6;
        in->sin6_port = htons(server->port);
        uint8_t *bytes = (uint8_t *)&in->sin6_addr;
        if (server->family == KERNEL_NET_INET) {
            bytes[10] = bytes[11] = 0xff;
            memcpy(bytes + 12, server->address, 4);
        } else {
            memcpy(bytes, server->address, 16);
        }
        size = sizeof(*in);
    }
#ifdef __APPLE__
    ((struct sockaddr *)&address)->sa_len = (uint8_t)size;
#endif
    if (!connect((int)socket, (struct sockaddr *)&address, size)) return 0;
    return errno == EINPROGRESS ? -LINUX_EINPROGRESS : -linux_errno_from_posix(errno);
}

static int dial_error(void *context, uintptr_t socket) {
    (void)context;
    struct pollfd ready = {.fd = (int)socket, .events = POLLOUT};
    if (poll(&ready, 1, 0) == 0) return -LINUX_EINPROGRESS;
    int error = 0;
    socklen_t size = sizeof(error);
    if (getsockopt((int)socket, SOL_SOCKET, SO_ERROR, &error, &size)) error = errno;
    return error ? -linux_errno_from_posix(error) : 0;
}

static int64_t dial_send(void *context, uintptr_t socket, const void *bytes, size_t size) {
    (void)context;
#ifdef MSG_NOSIGNAL
    ssize_t count = send((int)socket, bytes, size, MSG_NOSIGNAL);
#else
    ssize_t count = send((int)socket, bytes, size, 0);
#endif
    return count < 0 ? -linux_errno_from_posix(errno) : count;
}

static int64_t dial_recv(void *context, uintptr_t socket, void *bytes, size_t size) {
    (void)context;
    ssize_t count = recv((int)socket, bytes, size, 0);
    return count < 0 ? -linux_errno_from_posix(errno) : count;
}

static void dial_close(void *context, uintptr_t socket) {
    (void)context;
    close((int)socket);
}

KernelDialerHost posix_dialer_host(void (*done)(void *context, KernelObjectId description, uint32_t serial,
                                                uintptr_t socket, int error)) {
    return (KernelDialerHost){dial_open, dial_connect, dial_error, dial_send, dial_recv, dial_close, done};
}
