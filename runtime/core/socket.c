#include "socket.h"
#include "errno_map.h"
#include "file_io.h"
#include "instance.h"
#include "net/identity.h"
#include "net/loopback.h"
#include "netlink.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET NativeSocket;
typedef int SocketLength;
typedef WSAPOLLFD NativePoll;
#define BAD_SOCKET INVALID_SOCKET
#define close_socket closesocket
#define poll_socket WSAPoll
#define net_error WSAGetLastError
#define NET(name) WSA##name
#define WOULD_BLOCK WSAEWOULDBLOCK
#else
#include <errno.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
typedef int NativeSocket;
typedef socklen_t SocketLength;
typedef struct pollfd NativePoll;
#define BAD_SOCKET (-1)
#define close_socket close
#define poll_socket poll
#define net_error() errno
#define NET(name) name
#define WOULD_BLOCK EWOULDBLOCK
#endif

#include <limits.h>
#include <stdlib.h>
#include <string.h>

enum {
    LINUX_AF_UNIX = 1, LINUX_AF_INET = 2, LINUX_AF_INET6 = 10, LINUX_STREAM = 1, LINUX_TCP = 6, LINUX_IPV6 = 41,
    LINUX_DGRAM = 2, LINUX_UDP = 17,
    LINUX_SOL_SOCKET = 1, LINUX_MSG_PEEK = 2, LINUX_MSG_TRUNC = 0x20, LINUX_MSG_DONTWAIT = 0x40,
    LINUX_MSG_NOSIGNAL = 0x4000,
    LINUX_INET_BYTES = 16, LINUX_INET6_BYTES = 28,
};

// What the guest sees of an internet socket in the instance's loopback network (the section
// "The instance's loopback network" below).
typedef struct {
    uint32_t id;          // its name in the instance's table, 0 for none
    uint8_t options;      // KERNEL_LOOPBACK_REUSEADDR | _REUSEPORT | _V6ONLY, as the guest set them
    uint8_t published;    // its host socket is at a published host address
    uint8_t bound;        // `local` is its guest name
    uint8_t connected;    // `peer` is the guest name of its peer, a socket of the instance
    KernelNetEndpoint local, peer;
    KernelNetEndpoint host; // where its host socket is reached, with `id`
} InetNames;

typedef struct {
    NativeSocket handle;
    const GuestSockets *sockets; // the process's, for the transfers of its KernelFileOps
    InetNames net;
    unsigned flags, family, type;
    int listening;
    int connecting;
    int cached_reuseport;
    int cached_sndbuf;
    int cached_rcvbuf;
    int cached_v6only;
    int passcred;
#ifndef _WIN32
    char local_name[GUEST_UNIX_PATH + 1];
    int32_t pair_creator;
#endif
#ifdef _WIN32
    int reported_error;
#endif
} SocketObject;

static int linux_error(int error) {
#ifdef _WIN32
    return linux_errno_from_wsa(error);
#else
    return linux_errno_from_posix(error);
#endif
}

int guest_socket_resource(GuestFdResource resource) { return resource.kind == GUEST_FILE_SOCKET; }
int guest_socket_is_local(GuestFdResource resource) {
    return guest_socket_resource(resource) && ((SocketObject *)resource.metadata)->family == LINUX_AF_UNIX;
}
uintptr_t guest_socket_handle(GuestFdResource resource) { return ((SocketObject *)resource.metadata)->handle; }
int guest_socket_passcred(GuestFdResource resource) {
    return guest_socket_resource(resource) ? ((SocketObject *)resource.metadata)->passcred : 0;
}

// The instance's loopback network: see its section below.
enum { LOOPBACK_OUTSIDE = 1, LOOPBACK_DROP = 2 };
static void loopback_release(SocketObject *socket);
static int loopback_destination(SocketObject *socket, struct sockaddr_storage *peer, SocketLength *size);
static int loopback_received(SocketObject *socket, struct sockaddr_storage *peer);

static void close_guest_socket(GuestFdResource resource) {
    SocketObject *socket = resource.metadata;
    close_socket(socket->handle);
    loopback_release(socket);
    free(socket);
}

static const KernelFileOps socket_file_ops;

int guest_socket_fcntl(GuestFdResource resource, unsigned command, uint64_t value) {
    SocketObject *socket = resource.metadata;
    if (command == 3) return 2 | (socket->flags & GUEST_EVENT_NONBLOCK);
    if (command != 4) return -22;
    socket->flags = (socket->flags & ~GUEST_EVENT_NONBLOCK) | (value & GUEST_EVENT_NONBLOCK);
    return 0;
}

static int read_value(const GuestSockets *sockets, uint64_t address, void *value, size_t size) {
    if (guest_memory_prefix(sockets->memory, (GuestAddress){address}, size, GUEST_READ) != size) return -14;
    if (size) memcpy(value, guest_memory_data(sockets->memory, address), size);
    return 0;
}

static int writable(const GuestSockets *sockets, uint64_t address, size_t size) {
    return guest_memory_prefix(sockets->memory, (GuestAddress){address}, size, GUEST_WRITE) == size;
}

static int read_address(const GuestSockets *sockets, uint64_t address, uint32_t length,
                        struct sockaddr_storage *native, SocketLength *size) {
    unsigned char bytes[LINUX_INET6_BYTES];
    uint16_t family;
    if (length < sizeof(family) || length > sizeof(*native)) return -22;
    int error = read_value(sockets, address, &family, sizeof(family));
    if (error) return error;
    unsigned needed = family == LINUX_AF_INET ? LINUX_INET_BYTES : LINUX_INET6_BYTES;
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -97;
    if (length < needed) return -22;
    error = read_value(sockets, address, bytes, needed);
    if (error) return error;
    memset(native, 0, sizeof(*native));
    if (family == LINUX_AF_INET) {
        struct sockaddr_in *out = (void *)native;
        out->sin_family = AF_INET;
#ifdef __APPLE__
        out->sin_len = sizeof(*out);
#endif
        memcpy(&out->sin_port, bytes + 2, 2);
        memcpy(&out->sin_addr, bytes + 4, 4);
        *size = sizeof(*out);
    } else {
        struct sockaddr_in6 *out = (void *)native;
        out->sin6_family = AF_INET6;
#ifdef __APPLE__
        out->sin6_len = sizeof(*out);
#endif
        memcpy(&out->sin6_port, bytes + 2, 2);
        memcpy(&out->sin6_flowinfo, bytes + 4, 4);
        memcpy(&out->sin6_addr, bytes + 8, 16);
        memcpy(&out->sin6_scope_id, bytes + 24, 4);
        *size = sizeof(*out);
    }
    return 0;
}

static int output_capacity(const GuestSockets *sockets, uint64_t length, uint32_t limit, uint32_t *capacity) {
    if (read_value(sockets, length, capacity, sizeof(*capacity))) return -14;
    if (*capacity > INT32_MAX) return -22;
    if (*capacity > limit) *capacity = limit;
    if (!writable(sockets, length, sizeof(*capacity))) return -14;
    return 0;
}

static int write_output(const GuestSockets *sockets, uint64_t buffer, uint64_t length, uint32_t capacity,
                        const void *bytes, uint32_t size) {
    uint32_t count = capacity < size ? capacity : size;
    if (!writable(sockets, length, sizeof(size)) || !writable(sockets, buffer, count)) return -14;
    if (count) memcpy(guest_memory_data(sockets->memory, buffer), bytes, count);
    memcpy(guest_memory_data(sockets->memory, length), &size, sizeof(size));
    return 0;
}

static int write_address(const GuestSockets *sockets, uint64_t buffer, uint64_t length, uint32_t capacity,
                         const struct sockaddr_storage *native, const char *local_name) {
#ifndef _WIN32
    if (native->ss_family == AF_UNIX) {
        const struct sockaddr_un *in = (const void *)native;
        char translated[GUEST_UNIX_PATH] = {0};
        if ((!local_name || !*local_name) && in->sun_path[0] &&
            memchr(in->sun_path, 0, sizeof(in->sun_path)) && sockets->local_path)
            sockets->local_path(GUEST_LOCAL_NAME, -1, in->sun_path, translated);
        const char *name = local_name && *local_name ? local_name : translated;
        unsigned char bytes[2 + GUEST_UNIX_PATH + 1] = {LINUX_AF_UNIX, 0};
        if (name[0] == '@') {
            size_t n = strlen(name + 1);
            if (n >= GUEST_UNIX_PATH) n = GUEST_UNIX_PATH - 1;
            bytes[2] = 0;
            memcpy(bytes + 3, name + 1, n);
            return write_output(sockets, buffer, length, capacity, bytes, (uint32_t)(3 + n));
        }
        size_t size = *name ? strlen(name) + 1 : 0;
        memcpy(bytes + 2, name, size);
        return write_output(sockets, buffer, length, capacity, bytes, (uint32_t)(2 + size));
    }
#else
    (void)local_name;
#endif
    unsigned char bytes[LINUX_INET6_BYTES] = {0};
    uint16_t family;
    uint32_t size;
    if (native->ss_family == AF_INET) {
        const struct sockaddr_in *in = (const void *)native;
        family = LINUX_AF_INET;
        size = LINUX_INET_BYTES;
        memcpy(bytes + 2, &in->sin_port, 2);
        memcpy(bytes + 4, &in->sin_addr, 4);
    } else if (native->ss_family == AF_INET6) {
        const struct sockaddr_in6 *in = (const void *)native;
        family = LINUX_AF_INET6;
        size = LINUX_INET6_BYTES;
        memcpy(bytes + 2, &in->sin6_port, 2);
        memcpy(bytes + 4, &in->sin6_flowinfo, 4);
        memcpy(bytes + 8, &in->sin6_addr, 16);
        memcpy(bytes + 24, &in->sin6_scope_id, 4);
    } else return -97;
    memcpy(bytes, &family, 2);
    return write_output(sockets, buffer, length, capacity, bytes, size);
}

static int configure_handle(NativeSocket handle) {
#ifdef _WIN32
    u_long mode = 1;
    if (ioctlsocket(handle, (long)FIONBIO, &mode)) return -linux_error(net_error());
    if (!SetHandleInformation((HANDLE)handle, HANDLE_FLAG_INHERIT, 0)) return -5;
#else
    if (fcntl(handle, F_SETFD, FD_CLOEXEC) || fcntl(handle, F_SETFL, O_NONBLOCK)) return -linux_error(net_error());
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    if (setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled))) return -linux_error(net_error());
#endif
#endif
    return 0;
}

static int install_socket(const GuestSockets *sockets, NativeSocket handle, unsigned flags, unsigned family,
                          unsigned type) {
    int error = configure_handle(handle);
    if (error) { close_socket(handle); return error; }
    SocketObject *object = malloc(sizeof(*object));
    if (!object) { close_socket(handle); return -12; }
    *object = (SocketObject){.handle = handle, .sockets = sockets, .flags = flags, .family = family, .type = type};
    return guest_fd_add(sockets->files, (GuestFdResource){
                            .metadata = object, .kind = GUEST_FILE_SOCKET, .close = close_guest_socket,
                            .ops = &socket_file_ops},
                        flags & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

int guest_socket_import(const GuestSockets *sockets, uintptr_t handle, unsigned flags) {
#ifndef _WIN32
    int fd = (int)handle;
    struct sockaddr_storage ss;
    socklen_t slen = sizeof(ss);
    unsigned family = LINUX_AF_UNIX;
    if (getsockname(fd, (struct sockaddr *)&ss, &slen) == 0) {
        if (ss.ss_family == AF_INET) family = LINUX_AF_INET;
        else if (ss.ss_family == AF_INET6) family = LINUX_AF_INET6;
        else family = LINUX_AF_UNIX;
    }
    int stype = SOCK_STREAM;
    socklen_t tlen = sizeof(stype);
    (void)getsockopt(fd, SOL_SOCKET, SO_TYPE, &stype, &tlen);
    unsigned kind = (stype == SOCK_DGRAM) ? LINUX_DGRAM : LINUX_STREAM;
    return install_socket(sockets, fd, flags, family, kind);
#else
    (void)sockets; (void)handle; (void)flags;
    return -95;
#endif
}

static int make_socket(const GuestSockets *sockets, uint32_t family, uint32_t type, uint32_t protocol) {
    if (family == LINUX_AF_NETLINK) {
        unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
        if (kind != LINUX_DGRAM && kind != 3u) return -LINUX_ESOCKTNOSUPPORT; // SOCK_DGRAM or SOCK_RAW
        unsigned of = ((type & GUEST_EVENT_NONBLOCK) ? KOPEN_NONBLOCK : 0) |
                      ((type & GUEST_EVENT_CLOEXEC) ? KOPEN_CLOEXEC : 0);
        return kernel_netlink_create(sockets->files, (int)protocol, of, 1);
    }
#ifndef _WIN32
    if (family == LINUX_AF_UNIX && sockets->local_path) {
        unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
        if (kind != LINUX_STREAM && kind != LINUX_DGRAM && kind != 5u /* SOCK_SEQPACKET */) return -94;
        if (protocol) return -93;
        int native_kind = (kind == LINUX_DGRAM || kind == 5u) ? SOCK_DGRAM : SOCK_STREAM;
        NativeSocket handle = socket(AF_UNIX, native_kind, 0);
        if (handle != BAD_SOCKET && kind == 5u) {
            int sz = 262144;
            (void)setsockopt(handle, SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
            (void)setsockopt(handle, SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
        }
        return handle == BAD_SOCKET ? -linux_error(net_error()) : install_socket(sockets, handle, type, family, kind == 5u ? LINUX_DGRAM : kind);
    }
#endif
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -97;
    unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
    int native_type = SOCK_STREAM, native_protocol = IPPROTO_TCP;
    if (kind == LINUX_DGRAM) {
        native_type = SOCK_DGRAM;
        native_protocol = IPPROTO_UDP;
    } else if (kind != LINUX_STREAM) {
        return -94;
    }
    if (protocol && protocol != (kind == LINUX_DGRAM ? LINUX_UDP : LINUX_TCP)) return -93;
#ifdef _WIN32
    static int winsock_ready;
    if (!winsock_ready) {
        WSADATA data;
        int error = WSAStartup(MAKEWORD(2, 2), &data);
        if (error) return -linux_error(error);
        winsock_ready = 1;
    }
#endif
    NativeSocket handle = socket(family == LINUX_AF_INET ? AF_INET : AF_INET6, native_type, native_protocol);
    if (handle == BAD_SOCKET) return -linux_error(net_error());
    if (family == LINUX_AF_INET6) {
        // Linux AF_INET6 defaults to dual-stack (IPV6_V6ONLY = 0), whereas Windows defaults to 1.
        int v6only = 0;
        (void)setsockopt(handle, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&v6only, sizeof(v6only));
    }
    return install_socket(sockets, handle, type, family, kind);
}

#ifndef _WIN32
static int make_socketpair(const GuestSockets *sockets, const uint64_t args[6]) {
    if (args[0] != LINUX_AF_UNIX || !sockets->local_path) return -97;
    unsigned kind = (unsigned)(args[1] & ~(uint64_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC));
    if (kind != LINUX_STREAM && kind != LINUX_DGRAM && kind != 5u /* SOCK_SEQPACKET */) return -94;
    if (args[2]) return -93;
    int fds[2];
    if (!writable(sockets, args[3], sizeof(fds))) return -14;
    int native[2];
    int native_kind = (kind == LINUX_DGRAM || kind == 5u) ? SOCK_DGRAM : SOCK_STREAM;
    if (socketpair(AF_UNIX, native_kind, 0, native))
        return -linux_error(net_error());
    if (kind == 5u) {
        int sz = 262144;
        (void)setsockopt(native[0], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
        (void)setsockopt(native[0], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
        (void)setsockopt(native[1], SOL_SOCKET, SO_SNDBUF, &sz, sizeof(sz));
        (void)setsockopt(native[1], SOL_SOCKET, SO_RCVBUF, &sz, sizeof(sz));
    }
    unsigned stored_kind = kind == 5u ? LINUX_DGRAM : kind;
    fds[0] = install_socket(sockets, native[0], (unsigned)args[1], LINUX_AF_UNIX, stored_kind);
    if (fds[0] < 0) { close_socket(native[1]); return fds[0]; }
    fds[1] = install_socket(sockets, native[1], (unsigned)args[1], LINUX_AF_UNIX, stored_kind);
    if (fds[1] < 0) { guest_fd_close(sockets->files, fds[0]); return fds[1]; }
    for (size_t index = 0; index < 2; ++index) {
        SocketObject *object = guest_fd_get(sockets->files, fds[index])->metadata;
        object->pair_creator = getpid();
    }
    memcpy(guest_memory_data(sockets->memory, args[3]), fds, sizeof(fds));
    return 0;
}

static int local_bind_or_connect(const GuestSockets *sockets, SocketObject *object, GuestOperation op,
                                 uint64_t address, uint64_t length) {
    if (length <= 2 || length > 2 + GUEST_UNIX_PATH) return -22;
    unsigned char bytes[2 + GUEST_UNIX_PATH + 1] = {0};
    int error = read_value(sockets, address, bytes, (size_t)length);
    if (error) return error;
    if (bytes[0] != LINUX_AF_UNIX || bytes[1]) return -97;
    char abstract_key[GUEST_UNIX_PATH];
    const char *path = (const char *)bytes + 2;
    if (!*path) {
        if (length <= 3) return -95;
        size_t abs_len = (size_t)length - 3;
        if (abs_len >= sizeof(abstract_key) - 1) return -36;
        if (memchr(bytes + 3, 0, abs_len)) return -95;
        abstract_key[0] = '@';
        memcpy(abstract_key + 1, bytes + 3, abs_len);
        abstract_key[1 + abs_len] = '\0';
        path = abstract_key;
    }
    int bind = op == GUEST_BIND;
    error = sockets->local_path(bind ? GUEST_LOCAL_BIND : GUEST_LOCAL_CONNECT, object->handle, path, NULL);
    if (!error && bind) strcpy(object->local_name, path);
    return -linux_error(error);
}
#endif

static int poll_handle(NativeSocket handle, short events, int timeout, short *returned) {
    NativePoll query = {.fd = handle, .events = events};
    *returned = 0;
    if (poll_socket(&query, 1, timeout) < 0) return -linux_error(net_error());
    *returned = query.revents;
    return 0;
}

uint32_t guest_socket_poll(GuestFdResource resource, uint32_t events) {
    SocketObject *object = resource.metadata;
    short returned;
    short requested = ((events & (GUEST_EVENT_IN | GUEST_EVENT_RDHUP)) ? POLLIN : 0) |
                      ((events & GUEST_EVENT_OUT) ? POLLOUT : 0);
    if (poll_handle(object->handle, requested, 0, &returned)) return GUEST_EVENT_ERR;
    uint32_t flags = 0;
    if (returned & POLLOUT) {
        flags |= GUEST_EVENT_OUT;
        object->connecting = 0;
    }
    if (returned & (POLLERR | POLLNVAL)) {
        flags |= GUEST_EVENT_ERR;
        if (object->connecting) {
            // Failed nonblocking connect on Windows reports POLLERR without POLLOUT/POLLHUP;
            // Linux reports EPOLLOUT | EPOLLERR | EPOLLHUP.
            flags |= GUEST_EVENT_OUT | GUEST_EVENT_HUP;
            object->connecting = 0;
        }
    }
    if (returned & POLLHUP) flags |= GUEST_EVENT_HUP | GUEST_EVENT_IN | GUEST_EVENT_RDHUP;
    if (returned & POLLIN) {
        flags |= GUEST_EVENT_IN;
        char byte;
        if ((events & GUEST_EVENT_RDHUP) && !(flags & GUEST_EVENT_ERR) && object->type == LINUX_STREAM && !object->listening &&
            recv(object->handle, &byte, 1, MSG_PEEK) == 0) flags |= GUEST_EVENT_RDHUP;
    }
    return flags;
}

static int wait_socket(NativeSocket handle, int writing) {
    short events;
    int error = poll_handle(handle, writing ? POLLOUT : POLLIN, -1, &events);
    return error ? error : events & POLLNVAL ? -9 : 0;
}

typedef struct {
    const GuestSockets *sockets;
    unsigned flags;
} SocketTransfer;

static int64_t transfer(const void *context, GuestFdResource resource, void *buffer, size_t size, int writing) {
    const SocketTransfer *transfer = context;
    const GuestSockets *sockets = transfer->sockets;
    unsigned flags = transfer->flags;
    SocketObject *object = resource.metadata;
    NativeSocket handle = object->handle;
    int blocking = !(object->flags & GUEST_EVENT_NONBLOCK) && !(flags & LINUX_MSG_DONTWAIT);
    int mode = flags & LINUX_MSG_PEEK ? MSG_PEEK : 0;
#ifdef MSG_NOSIGNAL
    if (writing) mode |= MSG_NOSIGNAL;
#endif
    int64_t result;
    sockets->unlock();
    for (;;) {
        result = writing ? send(handle, buffer, (int)size, mode) : recv(handle, buffer, (int)size, mode);
        if (result >= 0) break;
        result = -linux_error(net_error());
        if (writing && result == -107 && object->type == LINUX_STREAM) result = -32;
        if (!blocking || result != -11) break;
        result = wait_socket(handle, writing);
        if (result) break;
    }
    sockets->lock();
    return result;
}

static int64_t transfer_packet(const GuestSockets *sockets, SocketObject *socket, void *data, size_t size,
                               struct sockaddr_storage *peer, SocketLength *peer_size,
                               unsigned flags, int writing) {
    int blocking = !(socket->flags & GUEST_EVENT_NONBLOCK) && !(flags & LINUX_MSG_DONTWAIT);
    int mode = flags & LINUX_MSG_PEEK ? MSG_PEEK : 0;
    int64_t result;
    sockets->unlock();
    for (;;) {
        if (writing) {
            result = sendto(socket->handle, (const char *)data, (int)size, mode,
                            *peer_size ? (const struct sockaddr *)peer : NULL, *peer_size);
        } else {
            *peer_size = sizeof(*peer);
            result = recvfrom(socket->handle, (char *)data, (int)size, mode, (struct sockaddr *)peer, peer_size);
        }
        if (result >= 0) {
            if (writing || loopback_received(socket, peer)) break;
            // A datagram the socket may not see is dropped, peeked or not.
            if (mode & MSG_PEEK) (void)recv(socket->handle, (char *)data, (int)size, 0);
            continue;
        }
        result = -linux_error(net_error());
        if (!blocking || result != -11) break;
        result = wait_socket(socket->handle, writing);
        if (result) break;
    }
    sockets->lock();
    return result;
}

static int64_t datagram(const GuestSockets *sockets, SocketObject *socket, const uint64_t args[6], int writing) {
    uint64_t flags = args[3];
    unsigned allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK | LINUX_MSG_TRUNC);
    if (flags & ~(uint64_t)allowed) return -95;
    if (writing && args[2] > GUEST_STREAM_CHUNK) return -90;
    size_t size = (size_t)(args[2] <= GUEST_STREAM_CHUNK ? args[2] : GUEST_STREAM_CHUNK);
    GuestAddress buffer = {args[1]};
    unsigned access = writing ? GUEST_READ : GUEST_WRITE;
    if (guest_memory_prefix(sockets->memory, buffer, size, access) != size) return -14;

    struct sockaddr_storage peer = {0};
    SocketLength peer_size = 0;
    uint32_t capacity = 0;
    if (args[4]) {
        int error;
        if (writing) {
            if (args[5] > sizeof(peer)) return -22;
            error = read_address(sockets, args[4], (uint32_t)args[5], &peer, &peer_size);
        } else {
            error = output_capacity(sockets, args[5], LINUX_INET6_BYTES, &capacity);
            if (!error && !writable(sockets, args[4], capacity)) error = -14;
        }
        if (error) return error;
    }
    if (writing) {
        int route = loopback_destination(socket, &peer, &peer_size);
        if (route) return route == LOOPBACK_DROP ? (int64_t)size : route;
    }
    size_t staging_size = writing ? size : GUEST_STREAM_CHUNK;
    unsigned char *staged = malloc(staging_size ? staging_size : 1);
    if (!staged) return -12;
    if (writing && size) memcpy(staged, guest_memory_data(sockets->memory, buffer.value), size);
    int64_t result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size, (unsigned)flags, writing);
    if (!writing && result >= 0) {
        size_t count = (size_t)result < size ? (size_t)result : size;
        if (guest_memory_prefix(sockets->memory, buffer, count, GUEST_WRITE) != count) result = -14;
        if (result >= 0 && args[4]) {
            int error = write_address(sockets, args[4], args[5], capacity, &peer, NULL);
            if (error) result = error;
        }
        if (result >= 0) {
            if (count) memcpy(guest_memory_data(sockets->memory, buffer.value), staged, count);
            if (!(flags & LINUX_MSG_TRUNC)) result = (int64_t)count;
        }
    }
    free(staged);
    return result;
}
static int64_t datagram_message(const GuestSockets *sockets, SocketObject *socket, const uint64_t args[6], int writing) {
    unsigned allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL :
                            LINUX_MSG_PEEK | LINUX_MSG_TRUNC | 0x40000000u); // MSG_CMSG_CLOEXEC
    uint64_t flags = args[2];
    if (flags & ~(uint64_t)allowed) return -95;

    GuestSocketMessage message;
    uint64_t address = args[1];
    int error = read_value(sockets, address, &message, sizeof(message));
    if (error) return error;
    if (!writing && !writable(sockets, address, sizeof(message))) return -14;
    if (writing && message.control_length) return -95;
    enum { MAX_VECTORS = 1024 };
    if (message.vector_count > MAX_VECTORS) return -90;
    GuestIOVec vectors[MAX_VECTORS];
    error = read_value(sockets, message.vectors, vectors, (size_t)message.vector_count * sizeof(*vectors));
    if (error) return error;

    struct sockaddr_storage peer = {0};
    SocketLength peer_size = 0;
    uint32_t capacity = message.name_length < LINUX_INET6_BYTES ? message.name_length : LINUX_INET6_BYTES;
    if (message.name) {
        if (writing) {
            error = read_address(sockets, message.name, message.name_length, &peer, &peer_size);
            if (error) return error;
        } else if (!writable(sockets, message.name, capacity)) return -14;
    }

    size_t size = 0, count = 0;
    while (count < message.vector_count) {
        GuestIOVec *vector = &vectors[count++];
        if (vector->length > GUEST_STREAM_CHUNK - size) {
            if (writing) return -90;
            vector->length = GUEST_STREAM_CHUNK - size;
        }
        size_t length = (size_t)vector->length;
        if (guest_memory_prefix(sockets->memory, vector->base, length, writing ? GUEST_READ : GUEST_WRITE) != length)
            return -14;
        size += length;
        if (!writing && size == GUEST_STREAM_CHUNK) break;
    }

    if (writing) {
        int route = loopback_destination(socket, &peer, &peer_size);
        if (route) return route == LOOPBACK_DROP ? (int64_t)size : route;
    }
    size_t staging_size = writing ? size : GUEST_STREAM_CHUNK;
    unsigned char *staged = malloc(staging_size ? staging_size : 1);
    if (!staged) return -12;
    if (writing) {
        size_t offset = 0;
        for (size_t i = 0; i < count; ++i) {
            size_t length = (size_t)vectors[i].length;
            if (length) memcpy(staged + offset, guest_memory_data(sockets->memory, vectors[i].base.value), length);
            offset += length;
        }
    }
    int64_t result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size, (unsigned)flags, writing);
    if (!writing && result >= 0) {
        size_t received = (size_t)result < size ? (size_t)result : size;
        size_t offset = 0;
        if (!writable(sockets, address, sizeof(message))) result = -14;
        for (size_t i = 0; result >= 0 && i < count && offset < received; ++i) {
            size_t length = (size_t)vectors[i].length;
            if (length > received - offset) length = received - offset;
            if (!writable(sockets, vectors[i].base.value, length)) result = -14;
            else if (length) memcpy(guest_memory_data(sockets->memory, vectors[i].base.value), staged + offset, length);
            offset += length;
        }
        if (result >= 0 && message.name) {
            error = write_address(sockets, message.name, address + offsetof(GuestSocketMessage, name_length),
                                  capacity, &peer, NULL);
            if (error) result = error;
        }
        if (result >= 0) {
            uint32_t output_flags = (size_t)result > size ? LINUX_MSG_TRUNC : 0;
            uint64_t no_control = 0;
            uint32_t no_name = 0;
            if (!message.name)
                memcpy(guest_memory_data(sockets->memory, address + offsetof(GuestSocketMessage, name_length)),
                       &no_name, sizeof(no_name));
            memcpy(guest_memory_data(sockets->memory, address + offsetof(GuestSocketMessage, control_length)),
                   &no_control, sizeof(no_control));
            memcpy(guest_memory_data(sockets->memory, address + offsetof(GuestSocketMessage, flags)),
                   &output_flags, sizeof(output_flags));
            if (!(flags & LINUX_MSG_TRUNC)) result = (int64_t)received;
        }
    }
    free(staged);
    return result;
}

static int64_t transfer_guest(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                              size_t size, int writing, unsigned flags) {
    SocketObject *socket = resource.metadata;
    if (socket->type == LINUX_DGRAM && size)
        return datagram(sockets, socket, (const uint64_t[6]){0, address.value, size, flags}, writing);
    SocketTransfer context = {sockets, flags};
    return guest_stream_rw(sockets->memory, resource, address, size, writing, transfer, &context);
}

int64_t guest_socket_rw(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                        size_t size, int writing) {
    return transfer_guest(sockets, resource, address, size, writing, 0);
}

int64_t guest_socket_writev(const GuestSockets *sockets, GuestFdResource resource,
                            const GuestIOVec *vectors, size_t count) {
    SocketTransfer context = {sockets, 0};
    return guest_stream_writev(sockets->memory, resource, vectors, count, transfer, &context);
}

int64_t guest_socket_readv(const GuestSockets *sockets, GuestFdResource resource,
                           const GuestIOVec *vectors, size_t count) {
    SocketTransfer context = {sockets, 0};
    return guest_stream_readv(sockets->memory, resource, vectors, count, transfer, &context);
}

// ---- As an open file ----------------------------------------------------------------------------
// What core/sys_file.c asks of any open file: read and write as recv and send without flags,
// which wait as the socket's blocking mode says, with the process locks dropped (GuestSockets).

static int64_t socket_transfer(SocketObject *socket, void *buffer, size_t size, int writing) {
    SocketTransfer context = {socket->sockets, 0};
    return transfer(&context, (GuestFdResource){.metadata = socket}, buffer, size, writing);
}

static int64_t socket_read(void *obj, void *buffer, size_t size, unsigned flags) {
    (void)flags;
    return socket_transfer(obj, buffer, size, 0);
}

static int64_t socket_write(void *obj, const void *buffer, size_t size, unsigned flags) {
    (void)flags;
    return socket_transfer(obj, (void *)buffer, size, 1);
}

static uint32_t socket_poll_mask(void *obj) {
    return guest_socket_poll((GuestFdResource){.metadata = obj}, GUEST_EVENT_IN | GUEST_EVENT_OUT | GUEST_EVENT_RDHUP);
}

static int socket_get_flags(void *obj) {
    return KOPEN_RDWR | (((SocketObject *)obj)->flags & GUEST_EVENT_NONBLOCK ? KOPEN_NONBLOCK : 0);
}

static int socket_set_flags(void *obj, unsigned flags) {
    SocketObject *socket = obj;
    socket->flags = (socket->flags & ~GUEST_EVENT_NONBLOCK) | (flags & KOPEN_NONBLOCK ? GUEST_EVENT_NONBLOCK : 0);
    return 0;
}

static int socket_stat(void *obj, KernelStat *out) {
    *out = (KernelStat){.ino = (uint64_t)((SocketObject *)obj)->handle, .mode = 0140777, .nlink = 1,
                        .uid = guest_effective_uid(), .gid = guest_effective_gid(), .blksize = 4096};
    return 0;
}

static int socket_describe(void *obj, char *out, size_t cap) {
    return kernel_file_inode_name(socket_stat, obj, out, cap);
}

static const KernelFileOps socket_file_ops = {
    .scope = KSCOPE_DESCRIPTION,
    .read = socket_read,
    .write = socket_write,
    .poll_mask = socket_poll_mask,
    .get_flags = socket_get_flags,
    .set_flags = socket_set_flags,
    .stat = socket_stat,
    .describe = socket_describe,
};

// ---- The instance's loopback network ------------------------------------------------------------
// TCP and UDP sockets on the guest's own addresses (127.0.0.0/8, ::1, the wildcard and eth0's
// address: kernel_net_classify) belong to the instance (core/net/loopback.h). Each is a host socket
// on the host's loopback, at a port the host picks, and the instance's table holds the guest's name
// for it. Guest names are turned into host addresses on the way in (bind, listen, connect, sendto)
// and back on the way out (accept, recvfrom, getsockname, getpeername); data, readiness, shutdown
// and SO_ERROR are the host socket's own. A destination outside goes to the host as it is.

static Instance *loopback_of(const SocketObject *socket) {
    Instance *instance = socket->sockets ? socket->sockets->instance : NULL;
    if (!instance || !instance->loopback) return NULL;
    return socket->family == LINUX_AF_INET || socket->family == LINUX_AF_INET6 ? instance : NULL;
}

static uint8_t loopback_protocol(const SocketObject *socket) {
    return socket->type == LINUX_DGRAM ? KERNEL_LOOPBACK_UDP : KERNEL_LOOPBACK_TCP;
}

static int64_t loopback_call(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name,
                             KernelLoopbackName *other) {
    KernelLoopbackName unused;
    return instance->loopback(instance, operation, name, other ? other : &unused);
}

// A host sockaddr as an endpoint; returns its Linux family, 0 for another.
static unsigned endpoint_of(const struct sockaddr_storage *native, KernelNetEndpoint *out) {
    const unsigned char *port;
    if (native->ss_family == AF_INET) {
        const struct sockaddr_in *in = (const void *)native;
        out->address = kernel_net_ipv4((const uint8_t *)&in->sin_addr);
        port = (const unsigned char *)&in->sin_port;
    } else if (native->ss_family == AF_INET6) {
        const struct sockaddr_in6 *in = (const void *)native;
        memcpy(out->address.bytes, &in->sin6_addr, 16);
        port = (const unsigned char *)&in->sin6_port;
    } else {
        return 0;
    }
    out->port = (uint16_t)(port[0] << 8 | port[1]);
    return native->ss_family == AF_INET ? LINUX_AF_INET : LINUX_AF_INET6;
}

// An endpoint as a host sockaddr of a socket of Linux family `family` (IPv4 v4-mapped in an IPv6
// one). Returns its size, 0 when an IPv4 socket cannot hold it.
static SocketLength native_of(const KernelNetEndpoint *endpoint, unsigned family, struct sockaddr_storage *out) {
    memset(out, 0, sizeof(*out));
    unsigned char port[2] = {(unsigned char)(endpoint->port >> 8), (unsigned char)endpoint->port};
    if (family == LINUX_AF_INET) {
        if (!kernel_net_is_ipv4(&endpoint->address)) return 0;
        struct sockaddr_in *in = (void *)out;
        in->sin_family = AF_INET;
#ifdef __APPLE__
        in->sin_len = sizeof(*in);
#endif
        memcpy(&in->sin_addr, endpoint->address.bytes + 12, 4);
        memcpy(&in->sin_port, port, 2);
        return sizeof(*in);
    }
    struct sockaddr_in6 *in = (void *)out;
    in->sin6_family = AF_INET6;
#ifdef __APPLE__
    in->sin6_len = sizeof(*in);
#endif
    memcpy(&in->sin6_addr, endpoint->address.bytes, 16);
    memcpy(&in->sin6_port, port, 2);
    return sizeof(*in);
}

static KernelNetAddress loopback_address(int ipv6) {
    KernelNetAddress address = {{0}};
    if (!ipv6) return kernel_net_ipv4((const uint8_t[4]){127, 0, 0, 1});
    address.bytes[15] = 1;
    return address;
}

static KernelNetAddress wildcard(unsigned family) {
    KernelNetAddress any = {{0}};
    return family == LINUX_AF_INET ? kernel_net_ipv4((const uint8_t[4]){0}) : any;
}

// The address a packet from a socket bound to the wildcard comes from: the loopback address of the
// destination's kind.
static KernelNetAddress source_for(const KernelNetAddress *bound, const KernelNetAddress *destination) {
    if (kernel_net_classify(bound) != KERNEL_NET_ANY) return *bound;
    if (kernel_net_classify(destination) == KERNEL_NET_GUEST) return *destination;
    return loopback_address(!kernel_net_is_ipv4(destination));
}

// Whether nothing on the host holds `host` any more: the host socket that did is closed in every
// process of the instance. It binds the address itself to find out; with SO_REUSEADDR on POSIX
// hosts, which gets past connections in TIME_WAIT that a listener left, not past a live socket.
static int host_name_free(uint8_t protocol, const KernelNetEndpoint *host) {
    unsigned family = kernel_net_is_ipv4(&host->address) ? LINUX_AF_INET : LINUX_AF_INET6;
    struct sockaddr_storage native;
    SocketLength size = native_of(host, family, &native);
    NativeSocket probe = socket(family == LINUX_AF_INET ? AF_INET : AF_INET6,
                                protocol == KERNEL_LOOPBACK_UDP ? SOCK_DGRAM : SOCK_STREAM, 0);
    if (probe == BAD_SOCKET) return 0;
#ifndef _WIN32
    int enabled = 1;
    (void)setsockopt(probe, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
#endif
    int free_name = !bind(probe, (const struct sockaddr *)&native, size);
    close_socket(probe);
    return free_name;
}

// Frees the names in the table whose host sockets are gone: those of processes that ended or
// closed them without telling the instance (close_guest_socket does when it can).
static void loopback_sweep(Instance *instance) {
    KernelLoopbackName cursor = {0}, name;
    while (!loopback_call(instance, KERNEL_LOOPBACK_NEXT, &cursor, &name)) {
        cursor.id = name.id;
        if (name.host.port && host_name_free(name.protocol, &name.host))
            loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
    }
}

// Applies BIND or LISTEN; a name in the way whose host socket is gone is freed and the operation
// tried again.
static int64_t loopback_claim(Instance *instance, KernelLoopbackOperation operation, KernelLoopbackName *name) {
    KernelLoopbackName request = *name, other;
    int64_t result = -LINUX_EADDRINUSE;
    for (int attempt = 0; attempt < 8; ++attempt) {
        *name = request;
        result = loopback_call(instance, operation, name, &other);
        if (result == -LINUX_ENOBUFS && !attempt) loopback_sweep(instance);
        else if (result != -LINUX_EADDRINUSE || !other.id || !other.host.port ||
                 !host_name_free(other.protocol, &other.host))
            break;
        else loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &other, NULL);
    }
    return result == -LINUX_ENOBUFS ? -LINUX_EADDRINUSE : result;
}

// Binds the socket to guest name `wanted` (port 0: an ephemeral one): reserves the name, binds the
// host socket on the host's loopback (or at the published host address), and records where.
static int loopback_bind(SocketObject *socket, Instance *instance, KernelNetEndpoint wanted) {
    if (socket->net.bound) return -LINUX_EINVAL;
    KernelNetClass kind = kernel_net_classify(&wanted.address);
    if (kind == KERNEL_NET_OUTSIDE) return -LINUX_EADDRNOTAVAIL;
    if (socket->family == LINUX_AF_INET && !kernel_net_is_ipv4(&wanted.address)) return -LINUX_EAFNOSUPPORT;
    uint8_t protocol = loopback_protocol(socket);
    unsigned options = socket->net.options;
    if (socket->family == LINUX_AF_INET || kernel_net_is_ipv4(&wanted.address)) options &= ~KERNEL_LOOPBACK_V6ONLY;
    KernelLoopbackName name = {.protocol = protocol, .flags = (uint8_t)options, .guest = wanted};
    int64_t result = loopback_claim(instance, KERNEL_LOOPBACK_BIND, &name);
    if (result) return (int)result;

    // Where the host socket goes: the published address; or the host's loopback, of the guest
    // name's kind (an IPv6 wildcard that covers IPv4 as 127.0.0.1, which IPv6 sockets reach
    // v4-mapped). A UDP socket on a wildcard takes the host's wildcard, so that it can also send
    // outside: datagrams that come to it from the host's loopback pass the table like any other.
    KernelNetEndpoint at = {.address = loopback_address(0)};
    int ipv6_only = !kernel_net_is_ipv4(&wanted.address) &&
                    (kind == KERNEL_NET_LOOPBACK || (options & KERNEL_LOOPBACK_V6ONLY));
    if (name.flags & KERNEL_LOOPBACK_PUBLISHED) at = name.host;
    else if (ipv6_only) at.address = loopback_address(1);
    else if (protocol == KERNEL_LOOPBACK_UDP && kind != KERNEL_NET_LOOPBACK) at.address = wildcard(LINUX_AF_INET);
    struct sockaddr_storage native;
    SocketLength size = native_of(&at, socket->family, &native);
#ifndef _WIN32
    // A published TCP port is a well-known host port, which the previous holder's connections may
    // still hold in TIME_WAIT.
    if ((name.flags & KERNEL_LOOPBACK_PUBLISHED) && protocol == KERNEL_LOOPBACK_TCP) {
        int enabled = 1;
        (void)setsockopt(socket->handle, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
    }
#endif
    SocketLength length = sizeof(native);
    if (!size || bind(socket->handle, (const struct sockaddr *)&native, size) ||
        getsockname(socket->handle, (struct sockaddr *)&native, &length)) {
        result = size ? -linux_error(net_error()) : -LINUX_EAFNOSUPPORT;
        loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
        return (int)result;
    }
    // A host wildcard is reached at the host's loopback.
    endpoint_of(&native, &name.host);
    if (kernel_net_classify(&name.host.address) == KERNEL_NET_ANY) name.host.address = loopback_address(0);
    loopback_call(instance, KERNEL_LOOPBACK_ATTACH, &name, NULL);
    socket->net.id = name.id;
    socket->net.published = (name.flags & KERNEL_LOOPBACK_PUBLISHED) != 0;
    socket->net.bound = 1;
    socket->net.local = name.guest;
    socket->net.host = name.host;
    return 0;
}

// Forgets the socket's name when it closes: at once for a TCP connection's, which only reserves its
// port (its host side may wait in TIME_WAIT), and otherwise once no process holds the host socket.
static void loopback_release(SocketObject *socket) {
    Instance *instance = loopback_of(socket);
    if (!instance || !socket->net.id) return;
    KernelLoopbackName name = {.id = socket->net.id};
    if ((loopback_protocol(socket) == KERNEL_LOOPBACK_TCP && socket->net.connected) ||
        host_name_free(loopback_protocol(socket), &socket->net.host))
        loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
}

// bind(2) on a socket of the instance.
static int loopback_bind_guest(SocketObject *socket, Instance *instance, const struct sockaddr_storage *address) {
    KernelNetEndpoint wanted;
    unsigned family = endpoint_of(address, &wanted);
    if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
    return loopback_bind(socket, instance, wanted);
}

static int loopback_listen(SocketObject *socket, Instance *instance) {
    if (socket->type != LINUX_STREAM) return -LINUX_EOPNOTSUPP;
    int error = socket->net.bound ? 0 : loopback_bind(socket, instance, (KernelNetEndpoint){.address = wildcard(socket->family)});
    if (error) return error;
    if (socket->net.id) {
        KernelLoopbackName name = {.id = socket->net.id};
        int64_t result = loopback_claim(instance, KERNEL_LOOPBACK_LISTEN, &name);
        if (result) return (int)result;
#ifndef _WIN32
        // Connections this listener accepts inherit it, so that their TIME_WAIT does not keep the
        // listener's host address taken once it closes (host_name_free).
        int enabled = 1;
        (void)setsockopt(socket->handle, SOL_SOCKET, SO_REUSEADDR, &enabled, sizeof(enabled));
#endif
    }
    return 0;
}

// A host socket of its own for a TCP socket bound in the loopback network that connects outside:
// the host socket on the host's loopback cannot. Its guest name goes; getsockname then reports the
// guest's own address with the port the host picks.
static int loopback_leave(SocketObject *object, Instance *instance) {
    if (kernel_net_classify(&object->net.local.address) == KERNEL_NET_LOOPBACK) return -LINUX_ENETUNREACH;
    if (object->type != LINUX_STREAM) return 0; // a UDP socket on a wildcard is on the host's wildcard
    NativeSocket fresh = socket(object->family == LINUX_AF_INET ? AF_INET : AF_INET6, SOCK_STREAM, IPPROTO_TCP);
    if (fresh == BAD_SOCKET) return -linux_error(net_error());
    int error = configure_handle(fresh);
    if (error) {
        close_socket(fresh);
        return error;
    }
    if (object->family == LINUX_AF_INET6) {
        int v6only = 0;
        (void)setsockopt(fresh, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&v6only, sizeof(v6only));
    }
#ifdef _WIN32
    close_socket(object->handle);
    object->handle = fresh;
#else
    // The guest's descriptor stays the same host descriptor.
    int moved = dup2(fresh, object->handle) < 0 ? -linux_error(errno) : configure_handle(object->handle);
    close_socket(fresh);
    if (moved) return moved;
#endif
    KernelLoopbackName name = {.id = object->net.id};
    loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &name, NULL);
    object->net = (InetNames){.options = object->net.options};
    return 0;
}

// The host address that a connection or datagram to guest name *destination reaches, as a host
// sockaddr of this socket: LOOPBACK_DROP when no socket of the instance has it. A wildcard
// destination is the loopback address, as on Linux.
static int loopback_route(SocketObject *socket, Instance *instance, KernelNetEndpoint *destination,
                          KernelLoopbackName *target, struct sockaddr_storage *native, SocketLength *size) {
    if (kernel_net_classify(&destination->address) == KERNEL_NET_ANY)
        destination->address = loopback_address(!kernel_net_is_ipv4(&destination->address));
    KernelLoopbackName name = {.protocol = loopback_protocol(socket), .guest = *destination};
    if (loopback_call(instance, KERNEL_LOOPBACK_CONNECT, &name, target)) return LOOPBACK_DROP;
    *size = native_of(&target->host, socket->family, native);
    return *size ? 0 : LOOPBACK_DROP;
}

static int connect_guest(const GuestSockets *sockets, GuestFdResource resource, const struct sockaddr_storage *address,
                         SocketLength size);

// connect(2) on a socket of the instance: LOOPBACK_OUTSIDE when the destination is outside, which
// the host connects to as it is (egress).
static int loopback_connect(const GuestSockets *sockets, GuestFdResource resource, Instance *instance,
                            const struct sockaddr_storage *address) {
    SocketObject *socket = resource.metadata;
    KernelNetEndpoint destination;
    unsigned family = endpoint_of(address, &destination);
    if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
    if (kernel_net_classify(&destination.address) == KERNEL_NET_OUTSIDE) {
        int error = socket->net.id ? loopback_leave(socket, instance) : 0;
        socket->net.connected = 0;
        return error ? error : LOOPBACK_OUTSIDE;
    }
    if (kernel_net_classify(&destination.address) == KERNEL_NET_ANY)
        destination.address = loopback_address(!kernel_net_is_ipv4(&destination.address));
    // Unbound, it takes an ephemeral port on the address it sends from, as Linux's autobind.
    if (!socket->net.bound) {
        KernelNetEndpoint source = {.address = socket->type == LINUX_STREAM
                                                   ? source_for(&(KernelNetAddress){{0}}, &destination.address)
                                                   : wildcard(socket->family)};
        int error = loopback_bind(socket, instance, source);
        if (error) return error;
    }
    if (socket->type == LINUX_DGRAM) {
        // A datagram socket only remembers its peer: each datagram finds the peer's host address
        // when it is sent (loopback_destination), so the peer may bind after this.
        socket->net.peer = destination;
        socket->net.connected = 1;
        return 0;
    }
    KernelLoopbackName target;
    struct sockaddr_storage native;
    SocketLength size;
    if (loopback_route(socket, instance, &destination, &target, &native, &size)) return -LINUX_ECONNREFUSED;
    socket->net.peer = destination;
    socket->net.connected = 1;
    int result = connect_guest(sockets, resource, &native, size);
    if (result == -LINUX_ECONNREFUSED && host_name_free(target.protocol, &target.host))
        loopback_call(instance, KERNEL_LOOPBACK_UNBIND, &target, NULL); // its listener is gone
    if (result && result != -LINUX_EINPROGRESS && result != -LINUX_EINTR && result != -LINUX_EALREADY)
        socket->net.connected = 0;
    return result;
}

// connect(2) to AF_UNSPEC: a datagram socket forgets its peer.
static int loopback_disconnect(SocketObject *socket) {
    if (socket->type == LINUX_STREAM) return socket->net.connected ? -LINUX_EISCONN : 0;
    socket->net.connected = 0;
    struct sockaddr unspecified = {.sa_family = AF_UNSPEC};
    (void)connect(socket->handle, &unspecified, sizeof(unspecified));
    return 0;
}

// The host destination of a datagram the socket sends: *peer (none when *size is 0: the socket's
// peer) turned into a host address when it is in the loopback network. 0 to send it, LOOPBACK_DROP
// when no socket of the instance has the name (a datagram to a closed port is lost), or an error.
static int loopback_destination(SocketObject *socket, struct sockaddr_storage *peer, SocketLength *size) {
    Instance *instance = loopback_of(socket);
    if (!instance) return 0;
    KernelNetEndpoint destination;
    if (*size) {
        unsigned family = endpoint_of(peer, &destination);
        if (family != socket->family) return socket->family == LINUX_AF_INET ? -LINUX_EAFNOSUPPORT : -LINUX_EINVAL;
        if (kernel_net_classify(&destination.address) == KERNEL_NET_OUTSIDE)
            return socket->net.id && kernel_net_classify(&socket->net.local.address) == KERNEL_NET_LOOPBACK
                       ? -LINUX_ENETUNREACH
                       : 0;
    } else if (socket->net.connected) {
        destination = socket->net.peer;
    } else {
        return 0; // the host's own peer, outside, or EDESTADDRREQ
    }
    if (!socket->net.bound) {
        int error = loopback_bind(socket, instance, (KernelNetEndpoint){.address = wildcard(socket->family)});
        if (error) return error;
    }
    KernelLoopbackName target;
    return loopback_route(socket, instance, &destination, &target, peer, size);
}

// The guest name of the host peer *peer of a socket of the instance, put back into *peer as a host
// sockaddr of the socket's family: 1, or 0 when it may not reach the socket. A peer on the host's
// loopback must be a socket of the instance, or come to a published port (the gateway is then its
// address); one outside is egress traffic and keeps its address.
static int loopback_admit(Instance *instance, uint8_t protocol, const InetNames *names, unsigned family,
                          struct sockaddr_storage *peer, KernelNetEndpoint *guest_peer, KernelNetEndpoint *local) {
    KernelLoopbackName name = {.protocol = protocol}, found;
    if (!endpoint_of(peer, &name.host)) return 0;
    KernelNetClass kind = kernel_net_classify(&name.host.address);
    if (kind == KERNEL_NET_OUTSIDE || kind == KERNEL_NET_GUEST) {
        if (!names->published && (protocol == KERNEL_LOOPBACK_TCP || names->connected)) return 0;
        *guest_peer = name.host;
    } else if (!loopback_call(instance, KERNEL_LOOPBACK_PEER, &name, &found)) {
        *guest_peer = found.guest;
        guest_peer->address = source_for(&found.guest.address, &names->local.address);
    } else if (names->published) {
        *guest_peer = (KernelNetEndpoint){.address = kernel_net_gateway_address(), .port = name.host.port};
    } else {
        return 0;
    }
    if (names->connected && protocol == KERNEL_LOOPBACK_UDP && !kernel_net_endpoint_equal(guest_peer, &names->peer))
        return 0;
    if (local) {
        *local = names->local;
        if (kernel_net_classify(&local->address) == KERNEL_NET_ANY)
            local->address = kernel_net_classify(&guest_peer->address) == KERNEL_NET_LOOPBACK
                                 ? source_for(&local->address, &guest_peer->address)
                                 : kernel_net_guest_address();
    }
    return native_of(guest_peer, family, peer) != 0;
}

// Whether a datagram the socket received from host peer *peer is one it may see, with *peer then
// its guest name.
static int loopback_received(SocketObject *socket, struct sockaddr_storage *peer) {
    Instance *instance = loopback_of(socket);
    KernelNetEndpoint guest_peer;
    return !instance || loopback_admit(instance, KERNEL_LOOPBACK_UDP, &socket->net, socket->family, peer, &guest_peer,
                                       NULL);
}

// getsockname and getpeername of a socket of the instance: 0 with *out, or an error.
static int loopback_name(SocketObject *socket, int peer, KernelNetEndpoint *out) {
    struct sockaddr_storage native;
    SocketLength size = sizeof(native);
    if (peer) {
        // A TCP socket has its peer once the host connection is up (ENOTCONN before).
        if (socket->type == LINUX_STREAM || !socket->net.connected) {
            if (getpeername(socket->handle, (struct sockaddr *)&native, &size)) return -linux_error(net_error());
            if (!socket->net.connected) return endpoint_of(&native, out) ? 0 : -LINUX_ENOTCONN;
        }
        *out = socket->net.peer;
        return 0;
    }
    if (socket->net.bound) {
        *out = socket->net.local;
        return 0;
    }
    // Outside, or not bound: the host's port, on the guest's own address rather than the host's.
    if (getsockname(socket->handle, (struct sockaddr *)&native, &size)) return -linux_error(net_error());
    if (!endpoint_of(&native, out)) return -LINUX_EINVAL;
    if (kernel_net_classify(&out->address) != KERNEL_NET_ANY)
        out->address = kernel_net_is_ipv4(&out->address) ? kernel_net_guest_address() : wildcard(LINUX_AF_INET6);
    else
        out->address = wildcard(socket->family);
    return 0;
}

// SO_REUSEADDR, SO_REUSEPORT and IPV6_V6ONLY of a socket of the instance are the guest's names'
// (KernelLoopbackName.flags): the host socket keeps its own. 1 when `args` is one of them.
static int loopback_option(const GuestSockets *sockets, SocketObject *socket, const uint64_t args[6], int reading,
                           int *result) {
    unsigned flag;
    if (args[1] == LINUX_SOL_SOCKET && args[2] == 2) flag = KERNEL_LOOPBACK_REUSEADDR;
    else if (args[1] == LINUX_SOL_SOCKET && args[2] == 15) flag = KERNEL_LOOPBACK_REUSEPORT;
    else if (args[1] == LINUX_IPV6 && args[2] == 26 && socket->family == LINUX_AF_INET6) flag = KERNEL_LOOPBACK_V6ONLY;
    else return 0;
    int value = (socket->net.options & flag) != 0;
    if (reading) {
        uint32_t capacity;
        *result = output_capacity(sockets, args[4], sizeof(value), &capacity);
        if (!*result) *result = write_output(sockets, args[3], args[4], capacity, &value, capacity);
        return 1;
    }
    if (args[4] < sizeof(value)) *result = -LINUX_EINVAL;
    else if (!(*result = read_value(sockets, args[3], &value, sizeof(value))))
        socket->net.options = (uint8_t)(value ? socket->net.options | flag : socket->net.options & ~flag);
    return 1;
}

static int write_endpoint(const GuestSockets *sockets, const SocketObject *socket, uint64_t buffer, uint64_t length,
                          uint32_t capacity, const KernelNetEndpoint *endpoint) {
    struct sockaddr_storage native;
    if (!native_of(endpoint, socket->family, &native)) return -LINUX_EINVAL;
    return write_address(sockets, buffer, length, capacity, &native, NULL);
}

static int connect_guest(const GuestSockets *sockets, GuestFdResource resource,
                         const struct sockaddr_storage *address, SocketLength size) {
    SocketObject *object = resource.metadata;
    NativeSocket handle = object->handle;
    int blocking = !(object->flags & GUEST_EVENT_NONBLOCK);
    if (!connect(handle, (const struct sockaddr *)address, size)) return 0;
    int error = linux_error(net_error());
    if (error != 11 && error != 115) return -error;
#ifdef _WIN32
    object->reported_error = 0;
#endif
    if (!blocking) {
        object->connecting = 1;
        return -LINUX_EINPROGRESS;
    }
    sockets->unlock();
    int result = wait_socket(handle, 1);
    if (!result) {
        SocketLength length = sizeof(error);
        if (getsockopt(handle, SOL_SOCKET, SO_ERROR, (char *)&error, &length)) error = net_error();
        result = -linux_error(error);
    }
    sockets->lock();
#ifdef _WIN32
    if (result < 0 && result != -4) object->reported_error = (int)-result;
#endif
    return result;
}

static int accept_guest(const GuestSockets *sockets, GuestFdResource resource, const uint64_t args[6]) {
    if (args[3] & ~(uint64_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) return -22;
    SocketObject *object = resource.metadata;
    uint32_t limit = object->family == LINUX_AF_UNIX ? 2 + GUEST_UNIX_PATH + 1 : LINUX_INET6_BYTES;
    uint32_t capacity;
    int error = args[1] ? output_capacity(sockets, args[2], limit, &capacity) : 0;
    if (error) return error;
    int blocking = !(object->flags & GUEST_EVENT_NONBLOCK);
    NativeSocket listener = object->handle, handle;
    struct sockaddr_storage address = {0};
    // In the instance's loopback network, a connection comes from one of its sockets or to a
    // published port; any other host process's is closed as it comes.
    Instance *instance = object->net.id ? loopback_of(object) : NULL;
    InetNames listening = object->net, accepted = {0};
    sockets->unlock();
    for (;;) {
        SocketLength size = sizeof(address);
        handle = accept(listener, (struct sockaddr *)&address, &size);
        if (handle != BAD_SOCKET) {
            if (!instance || loopback_admit(instance, KERNEL_LOOPBACK_TCP, &listening, object->family, &address,
                                             &accepted.peer, &accepted.local))
                break;
            close_socket(handle);
            continue;
        }
        error = -linux_error(net_error());
        if (!blocking || error != -11) break;
        error = wait_socket(listener, 0);
        if (error) break;
    }
    sockets->lock();
    if (handle == BAD_SOCKET) return error;
    error = args[1] ? write_address(sockets, args[1], args[2], capacity, &address, NULL) : 0;
    if (error) { close_socket(handle); return error; }
    int fd = install_socket(sockets, handle, (unsigned)args[3], object->family, LINUX_STREAM);
    if (fd >= 0 && instance) {
        SocketObject *socket = guest_fd_get(sockets->files, fd)->metadata;
        accepted.bound = accepted.connected = 1;
        socket->net = accepted;
    }
#ifndef _WIN32
    if (fd >= 0 && object->family == LINUX_AF_UNIX) {
        SocketObject *accepted = guest_fd_get(sockets->files, fd)->metadata;
        strcpy(accepted->local_name, object->local_name);
    }
#endif
    return fd;
}

#ifndef _WIN32
// The effective ids of the peer of a connected Unix socket. getpeereid is the BSD interface;
// Linux reports the same through SO_PEERCRED.
static int peer_ids(NativeSocket handle, uid_t *uid, gid_t *gid) {
#ifdef SO_PEERCRED
    struct ucred peer;
    socklen_t size = sizeof(peer);
    if (getsockopt(handle, SOL_SOCKET, SO_PEERCRED, &peer, &size)) return -1;
    *uid = peer.uid;
    *gid = peer.gid;
    return 0;
#else
    return getpeereid(handle, uid, gid);
#endif
}
#endif

static int socket_option(const GuestSockets *sockets, SocketObject *socket, const uint64_t args[6], int reading) {
    NativeSocket handle = socket->handle;
#ifndef _WIN32
    if (reading && args[1] == LINUX_SOL_SOCKET && args[2] == 17 && socket->family == LINUX_AF_UNIX) {
        struct { int32_t pid; uint32_t uid, gid; } credentials = {0, UINT32_MAX, UINT32_MAX};
        uint32_t capacity;
        int error = output_capacity(sockets, args[4], sizeof(credentials), &capacity);
        if (error) return error;
        uid_t uid;
        gid_t gid;
        if (socket->pair_creator) {
            credentials.pid = socket->pair_creator;
            credentials.uid = GUEST_DEFAULT_UID;
            credentials.gid = GUEST_DEFAULT_GID;
        } else if (!peer_ids(handle, &uid, &gid)) {
            // Pathname connections use the broker on the host, so the native
            // peer PID is not a stable guest identity. PID 0 denotes unmapped.
            credentials.uid = uid == geteuid() ? GUEST_DEFAULT_UID : 65534;
            credentials.gid = gid == getegid() ? GUEST_DEFAULT_GID : 65534;
        } else if (errno != ENOTCONN) {
            return -linux_error(errno);
        }
        return write_output(sockets, args[3], args[4], capacity, &credentials, capacity);
    }
#endif
    int level, option;
    if (args[1] == LINUX_SOL_SOCKET) {
        level = SOL_SOCKET;
        switch (args[2]) {
        case 2: option = SO_REUSEADDR; break;
        case 3: option = SO_TYPE; break;
        case 4: option = SO_ERROR; break;
        case 6: option = SO_BROADCAST; break;
        case 7: option = SO_SNDBUF; break;
        case 8: option = SO_RCVBUF; break;
        case 9: option = SO_KEEPALIVE; break;
        case 15: // SO_REUSEPORT (cached on Windows, forwarded on macOS)
#ifdef SO_REUSEPORT
            option = SO_REUSEPORT;
            break;
#else
            if (!reading) {
                int v = 0;
                if (args[4] < sizeof(v)) return -LINUX_EINVAL;
                int err = read_value(sockets, args[3], &v, sizeof(v));
                if (err) return err;
                socket->cached_reuseport = v ? 1 : 0;
                return 0;
            } else {
                uint32_t cap;
                int err = output_capacity(sockets, args[4], sizeof(int), &cap);
                if (err) return err;
                return write_output(sockets, args[3], args[4], cap, &socket->cached_reuseport, cap);
            }
#endif
        case 16: // SO_PASSCRED
            if (!reading) {
                int v = 0;
                if (args[4] < sizeof(v)) return -LINUX_EINVAL;
                int err = read_value(sockets, args[3], &v, sizeof(v));
                if (err) return err;
                socket->passcred = v ? 1 : 0;
                return 0;
            } else {
                uint32_t cap;
                int err = output_capacity(sockets, args[4], sizeof(int), &cap);
                if (err) return err;
                return write_output(sockets, args[3], args[4], cap, &socket->passcred, cap);
            }
        case 20: case 21: // SO_RCVTIMEO / SO_SNDTIMEO
            return reading ? -LINUX_ENOPROTOOPT : 0;
        case 30: option = SO_ACCEPTCONN; break;
        default: return -LINUX_ENOPROTOOPT;
        }
    } else if (args[1] == LINUX_TCP && args[2] == 1) {
        level = IPPROTO_TCP;
        option = TCP_NODELAY;
    } else if (args[1] == LINUX_TCP && args[2] == 3) {
        // TCP_CORK -> TCP_NOPUSH on BSD/Darwin, no-op on Windows.
#ifdef TCP_NOPUSH
        level = IPPROTO_TCP;
        option = TCP_NOPUSH;
#else
        return reading ? -LINUX_ENOPROTOOPT : 0;
#endif
    } else if (args[1] == LINUX_TCP && (args[2] == 4 || args[2] == 5 || args[2] == 6)) {
        // TCP_KEEPIDLE / TCP_KEEPINTVL / TCP_KEEPCNT: accept as no-op for Go/Rust/Node tuning
        return reading ? -LINUX_ENOPROTOOPT : 0;
    } else if (args[1] == LINUX_IPV6 && args[2] == 26) {
        level = IPPROTO_IPV6;
        option = IPV6_V6ONLY;
    } else return -LINUX_ENOPROTOOPT;

    int value;
    if (!reading) {
        if (args[4] < sizeof(value)) return -LINUX_EINVAL;
        int error = read_value(sockets, args[3], &value, sizeof(value));
        if (error) return error;
        if (setsockopt(handle, level, option, (const char *)&value, sizeof(value)))
            return -linux_error(net_error());
        if (args[1] == LINUX_SOL_SOCKET && args[2] == 7) socket->cached_sndbuf = value * 2;
        if (args[1] == LINUX_SOL_SOCKET && args[2] == 8) socket->cached_rcvbuf = value * 2;
        if (args[1] == LINUX_IPV6 && args[2] == 26) socket->cached_v6only = value ? 1 : 0;
        return 0;
    }
    uint32_t capacity;
    int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
    if (error) return error;
    if (args[1] == LINUX_SOL_SOCKET && args[2] == 7 && socket->cached_sndbuf > 0)
        return write_output(sockets, args[3], args[4], capacity, &socket->cached_sndbuf, capacity);
    if (args[1] == LINUX_SOL_SOCKET && args[2] == 8 && socket->cached_rcvbuf > 0)
        return write_output(sockets, args[3], args[4], capacity, &socket->cached_rcvbuf, capacity);
    SocketLength size = sizeof(value);
    if (getsockopt(handle, level, option, (char *)&value, &size)) return -linux_error(net_error());
    if (args[1] == LINUX_SOL_SOCKET && args[2] == 4) {
        value = linux_error(value);
#ifdef _WIN32
        // Some Winsock providers retain a failed connect error after SO_ERROR.
        int previous = socket->reported_error;
        socket->reported_error = value;
        if (value == previous) value = 0;
#endif
    }
    return write_output(sockets, args[3], args[4], capacity, &value, capacity);
}

static int64_t socket_operation(const GuestSockets *sockets, GuestFdResource resource,
                                GuestOperation op, const uint64_t args[6]) {
    SocketObject *object = resource.metadata;
    NativeSocket handle = object->handle;
    struct sockaddr_storage address = {0};
    SocketLength size = sizeof(address);
    uint32_t capacity;
    int error;
    switch (op) {
    case GUEST_BIND: case GUEST_CONNECT: {
#ifndef _WIN32
        if (object->family == LINUX_AF_UNIX)
            return local_bind_or_connect(sockets, object, op, args[1], args[2]);
#endif
        Instance *instance = loopback_of(object);
        uint16_t family = 0;
        if (instance && op == GUEST_CONNECT && args[2] >= sizeof(family) &&
            !read_value(sockets, args[1], &family, sizeof(family)) && family == 0)
            return loopback_disconnect(object);
        error = read_address(sockets, args[1], (uint32_t)args[2], &address, &size);
        if (error) return error;
        if (instance && op == GUEST_BIND) return loopback_bind_guest(object, instance, &address);
        if (instance) {
            error = loopback_connect(sockets, resource, instance, &address);
            if (error != LOOPBACK_OUTSIDE) return error;
        }
        if (op == GUEST_CONNECT) return connect_guest(sockets, resource, &address, size);
        return bind(handle, (const struct sockaddr *)&address, size) ? -linux_error(net_error()) : 0;
    }
    case GUEST_LISTEN: {
        Instance *instance = loopback_of(object);
        if (instance && (error = loopback_listen(object, instance))) return error;
        if (listen(handle, (int)(uint32_t)args[1])) return -linux_error(net_error());
        object->listening = 1;
        return 0;
    }
    case GUEST_ACCEPT4: return accept_guest(sockets, resource, args);
    case GUEST_GETSOCKNAME: case GUEST_GETPEERNAME: {
        uint32_t limit = object->family == LINUX_AF_UNIX ? 2 + GUEST_UNIX_PATH + 1 : LINUX_INET6_BYTES;
        error = output_capacity(sockets, args[2], limit, &capacity);
        if (error) return error;
        if (loopback_of(object)) {
            KernelNetEndpoint name;
            error = loopback_name(object, op == GUEST_GETPEERNAME, &name);
            return error ? error : write_endpoint(sockets, object, args[1], args[2], capacity, &name);
        }
        error = op == GUEST_GETSOCKNAME ? getsockname(handle, (struct sockaddr *)&address, &size)
                                        : getpeername(handle, (struct sockaddr *)&address, &size);
        const char *name = NULL;
#ifndef _WIN32
        if (op == GUEST_GETSOCKNAME) name = object->local_name;
#endif
        return error ? -linux_error(net_error()) : write_address(sockets, args[1], args[2], capacity, &address, name);
    }
    case GUEST_SHUTDOWN:
        if (args[1] > 2) return -22;
        return shutdown(handle, (int)args[1]) ? -linux_error(net_error()) : 0;
    case GUEST_SETSOCKOPT: case GUEST_GETSOCKOPT:
        if (loopback_of(object) && loopback_option(sockets, object, args, op == GUEST_GETSOCKOPT, &error)) return error;
        return socket_option(sockets, object, args, op == GUEST_GETSOCKOPT);
    case GUEST_SENDMSG: case GUEST_RECVMSG:
        if (object->type != LINUX_DGRAM) return -95;
        return datagram_message(sockets, object, args, op == GUEST_SENDMSG);
    case GUEST_SENDTO: case GUEST_RECVFROM: {
        int writing = op == GUEST_SENDTO;
        if (object->type == LINUX_DGRAM) return datagram(sockets, object, args, writing);
        uint64_t flags = args[3];
        unsigned allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK);
        if (flags & ~((uint64_t)allowed)) return -95;
        if (writing && args[4]) {
            uint32_t length = (uint32_t)args[5];
            if (length > sizeof(struct sockaddr_storage)) return -22;
            if (guest_memory_prefix(sockets->memory, (GuestAddress){args[4]}, length, GUEST_READ) != length)
                return -14;
        }
        GuestAddress buffer = {args[1]};
        size_t size = args[2] > GUEST_STREAM_CHUNK ? GUEST_STREAM_CHUNK : args[2];
        if (guest_memory_prefix(sockets->memory, buffer, size, writing ? GUEST_READ : GUEST_WRITE) != size) return -14;
        int64_t result = transfer_guest(sockets, resource, buffer, size, writing, (unsigned)flags);
        if (!writing && args[4] && result >= 0) {
            error = output_capacity(sockets, args[5], 0, &capacity);
            if (!error) error = write_output(sockets, args[4], args[5], capacity, NULL, 0);
            if (error) return error;
        }
        return result;
    }
    default: return -38;
    }
}

static int64_t kernel_socket_op(const GuestSockets *sockets, GuestFdResource resource,
                                GuestOperation op, const uint64_t args[6]) {
    const KernelFileOps *ops = resource.ops;
    if (!ops) return -LINUX_ENOTSOCK;
    switch (op) {
    case GUEST_BIND: {
        if (!ops->bind) return -LINUX_EOPNOTSUPP;
        unsigned char buf[128];
        uint32_t len = (uint32_t)args[2];
        if (len > sizeof(buf)) return -LINUX_EINVAL;
        int err = read_value(sockets, args[1], buf, len);
        return err ? err : ops->bind(resource.metadata, buf, len);
    }
    case GUEST_GETSOCKNAME: {
        if (!ops->getsockname) return -LINUX_EOPNOTSUPP;
        uint32_t cap = 0;
        int err = output_capacity(sockets, args[2], 128, &cap);
        if (err) return err;
        unsigned char buf[128];
        uint32_t out_len = cap;
        err = ops->getsockname(resource.metadata, buf, &out_len);
        return err ? err : write_output(sockets, args[1], args[2], cap, buf, out_len);
    }
    case GUEST_SENDTO: {
        if (!ops->sendto) return -LINUX_EOPNOTSUPP;
        size_t len = (size_t)args[2];
        if (len > GUEST_STREAM_CHUNK) return -LINUX_EMSGSIZE;
        if (guest_memory_prefix(sockets->memory, (GuestAddress){args[1]}, len, GUEST_READ) != len)
            return -LINUX_EFAULT;
        unsigned char addr[128];
        uint32_t alen = (uint32_t)args[5];
        if (args[4] && alen) {
            if (alen > sizeof(addr)) return -LINUX_EINVAL;
            int err = read_value(sockets, args[4], addr, alen);
            if (err) return err;
        }
        return ops->sendto(resource.metadata, guest_memory_data(sockets->memory, args[1]),
                           len, (uint32_t)args[3], args[4] ? addr : NULL, alen);
    }
    case GUEST_RECVFROM: {
        if (!ops->recvfrom) return -LINUX_EOPNOTSUPP;
        size_t len = (size_t)(args[2] > GUEST_STREAM_CHUNK ? GUEST_STREAM_CHUNK : args[2]);
        if (guest_memory_prefix(sockets->memory, (GuestAddress){args[1]}, len, GUEST_WRITE) != len)
            return -LINUX_EFAULT;
        uint32_t cap = 0;
        if (args[4]) {
            int err = output_capacity(sockets, args[5], 128, &cap);
            if (err) return err;
        }
        unsigned char addr[128];
        uint32_t out_alen = cap;
        int64_t n = ops->recvfrom(resource.metadata, guest_memory_data(sockets->memory, args[1]),
                                  len, (uint32_t)args[3], args[4] ? addr : NULL,
                                  args[4] ? &out_alen : NULL);
        if (n >= 0 && args[4]) {
            int err = write_output(sockets, args[4], args[5], cap, addr, out_alen);
            if (err) return err;
        }
        return n;
    }
    case GUEST_SENDMSG:
    case GUEST_RECVMSG: {
        int writing = (op == GUEST_SENDMSG);
        if (writing ? !ops->sendto : !ops->recvfrom) return -LINUX_EOPNOTSUPP;
        GuestSocketMessage msg;
        int err = read_value(sockets, args[1], &msg, sizeof(msg));
        if (err) return err;
        if (!writing && !writable(sockets, args[1], sizeof(msg))) return -LINUX_EFAULT;
        if (msg.vector_count > 64) return -LINUX_EINVAL;
        GuestIOVec vecs[64];
        if (msg.vector_count) {
            err = read_value(sockets, msg.vectors, vecs, (size_t)msg.vector_count * sizeof(*vecs));
            if (err) return err;
        }
        size_t total = 0;
        for (size_t i = 0; i < msg.vector_count; ++i) {
            if (vecs[i].length > GUEST_STREAM_CHUNK - total) vecs[i].length = GUEST_STREAM_CHUNK - total;
            if (guest_memory_prefix(sockets->memory, vecs[i].base, (size_t)vecs[i].length,
                                    writing ? GUEST_READ : GUEST_WRITE) != (size_t)vecs[i].length)
                return -LINUX_EFAULT;
            total += (size_t)vecs[i].length;
        }
        unsigned char *tmp = malloc(total ? total : 1);
        if (!tmp) return -LINUX_ENOMEM;
        if (writing) {
            size_t off = 0;
            for (size_t i = 0; i < msg.vector_count; ++i) {
                if (vecs[i].length) memcpy(tmp + off, guest_memory_data(sockets->memory, vecs[i].base.value), (size_t)vecs[i].length);
                off += (size_t)vecs[i].length;
            }
            int64_t r = ops->sendto(resource.metadata, tmp, total, (uint32_t)args[2], NULL, 0);
            free(tmp);
            return r;
        }
        unsigned char addr[128];
        uint32_t alen = msg.name ? (msg.name_length < sizeof(addr) ? msg.name_length : (uint32_t)sizeof(addr)) : 0;
        int64_t n = ops->recvfrom(resource.metadata, tmp, total, (uint32_t)args[2],
                                  msg.name ? addr : NULL, msg.name ? &alen : NULL);
        if (n >= 0) {
            size_t got = (size_t)n < total ? (size_t)n : total;
            size_t off = 0;
            for (size_t i = 0; i < msg.vector_count && off < got; ++i) {
                size_t chunk = (size_t)vecs[i].length;
                if (chunk > got - off) chunk = got - off;
                if (chunk) memcpy(guest_memory_data(sockets->memory, vecs[i].base.value), tmp + off, chunk);
                off += chunk;
            }
            if (msg.name) {
                err = write_output(sockets, msg.name, args[1] + offsetof(GuestSocketMessage, name_length),
                                   msg.name_length, addr, alen);
                if (err) n = err;
            }
            uint64_t zero64 = 0;
            uint32_t out_flags = ((size_t)n > total) ? LINUX_MSG_TRUNC : 0;
            memcpy(guest_memory_data(sockets->memory, args[1] + offsetof(GuestSocketMessage, control_length)), &zero64, 8);
            memcpy(guest_memory_data(sockets->memory, args[1] + offsetof(GuestSocketMessage, flags)), &out_flags, 4);
        }
        free(tmp);
        return n;
    }
    case GUEST_SHUTDOWN:
        return ops->shutdown ? ops->shutdown(resource.metadata, (int)args[1]) : -LINUX_ENOTSOCK;
    case GUEST_SETSOCKOPT:
        return 0; // Tolerate SO_RCVBUF / SO_SNDBUF / NETLINK_EXT_ACK tuning on kernel sockets
    case GUEST_GETSOCKOPT: {
        int zero = 0;
        uint32_t cap = 0;
        int err = output_capacity(sockets, args[4], sizeof(zero), &cap);
        return err ? err : write_output(sockets, args[3], args[4], cap, &zero, cap);
    }
    default:
        return -LINUX_EOPNOTSUPP;
    }
}

int64_t guest_socket_operation(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SOCKET) return make_socket(sockets, args[0], args[1], args[2]);
#ifndef _WIN32
    if (op == GUEST_SOCKETPAIR) return make_socketpair(sockets, args);
#endif
    GuestFileDescription *file = guest_fd_acquire(sockets->files, (int)(uint32_t)args[0]);
    if (!file) return -9;
    GuestFdResource resource = *guest_file_resource(file);
    int64_t result = guest_socket_resource(resource)
                         ? socket_operation(sockets, resource, op, args)
                         : (resource.kind == GUEST_FILE_KERNEL ? kernel_socket_op(sockets, resource, op, args) : -88);
    guest_file_release(file);
    return result;
}
