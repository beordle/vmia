#include "socket.h"
#include "file_io.h"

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

typedef struct {
    NativeSocket handle;
    unsigned flags, family, type;
    int listening;
#ifndef _WIN32
    char local_name[GUEST_UNIX_PATH + 1];
    int32_t pair_creator;
#endif
#ifdef _WIN32
    int reported_error;
#endif
} SocketObject;

static int linux_error(int error) {
    switch (error) {
    case 0: return 0;
    case WOULD_BLOCK: return 11;
    case NET(EINTR): return 4;
    case NET(EBADF): return 9;
    case NET(EACCES): return 13;
    case NET(EFAULT): return 14;
    case NET(EINVAL): return 22;
    case NET(EMFILE): return 24;
    case NET(ENOTSOCK): return 88;
    case NET(EDESTADDRREQ): return 89;
    case NET(EMSGSIZE): return 90;
    case NET(EPROTOTYPE): return 91;
    case NET(ENOPROTOOPT): return 92;
    case NET(EPROTONOSUPPORT): return 93;
    case NET(EOPNOTSUPP): return 95;
    case NET(EAFNOSUPPORT): return 97;
    case NET(EADDRINUSE): return 98;
    case NET(EADDRNOTAVAIL): return 99;
    case NET(ENETDOWN): return 100;
    case NET(ENETUNREACH): return 101;
    case NET(ECONNABORTED): return 103;
    case NET(ECONNRESET): return 104;
    case NET(ENOBUFS): return 105;
    case NET(EISCONN): return 106;
    case NET(ENOTCONN): return 107;
    case NET(ETIMEDOUT): return 110;
    case NET(ECONNREFUSED): return 111;
    case NET(EHOSTUNREACH): return 113;
    case NET(EALREADY): return 114;
    case NET(EINPROGRESS): return 115;
#ifdef _WIN32
    case WSAESHUTDOWN: return 32;
#else
    case EPIPE: return 32;
    case EPERM: return 1;
    case ENOMEM: return 12;
    case ENOENT: return 2;
    case ENOTDIR: return 20;
    case EROFS: return 30;
    case ENAMETOOLONG: return 36;
    case ELOOP: return 40;
#endif
    default: return 5;
    }
}

int guest_socket_resource(GuestFdResource resource) { return resource.kind == GUEST_FILE_SOCKET; }
int guest_socket_is_local(GuestFdResource resource) {
    return guest_socket_resource(resource) && ((SocketObject *)resource.metadata)->family == LINUX_AF_UNIX;
}
uintptr_t guest_socket_handle(GuestFdResource resource) { return ((SocketObject *)resource.metadata)->handle; }

static void close_guest_socket(GuestFdResource resource) {
    SocketObject *socket = resource.metadata;
    close_socket(socket->handle);
    free(socket);
}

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
    *object = (SocketObject){.handle = handle, .flags = flags, .family = family, .type = type};
    return guest_fd_add(sockets->files, (GuestFdResource){
                            .metadata = object, .kind = GUEST_FILE_SOCKET, .close = close_guest_socket},
                        flags & GUEST_EVENT_CLOEXEC ? GUEST_FD_CLOEXEC : 0);
}

static int make_socket(const GuestSockets *sockets, uint32_t family, uint32_t type, uint32_t protocol) {
#ifndef _WIN32
    if (family == LINUX_AF_UNIX && sockets->local_path) {
        if ((type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) != LINUX_STREAM) return -94;
        if (protocol) return -93;
        NativeSocket handle = socket(AF_UNIX, SOCK_STREAM, 0);
        return handle == BAD_SOCKET ? -linux_error(net_error()) : install_socket(sockets, handle, type, family, LINUX_STREAM);
    }
#endif
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -97;
    unsigned kind = type & ~(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC);
    int native_type = SOCK_STREAM, native_protocol = IPPROTO_TCP;
#ifndef _WIN32
    if (kind == LINUX_DGRAM) {
        native_type = SOCK_DGRAM;
        native_protocol = IPPROTO_UDP;
    }
    else
#endif
    if (kind != LINUX_STREAM) return -94;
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
    return handle == BAD_SOCKET ? -linux_error(net_error()) : install_socket(sockets, handle, type, family, kind);
}

#ifndef _WIN32
static int make_socketpair(const GuestSockets *sockets, const uint64_t args[6]) {
    if (args[0] != LINUX_AF_UNIX || !sockets->local_path) return -97;
    if ((args[1] & ~(uint64_t)(GUEST_EVENT_NONBLOCK | GUEST_EVENT_CLOEXEC)) != LINUX_STREAM) return -94;
    if (args[2]) return -93;
    int fds[2];
    if (!writable(sockets, args[3], sizeof(fds))) return -14;
    int native[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, native)) return -linux_error(net_error());
    fds[0] = install_socket(sockets, native[0], (unsigned)args[1], LINUX_AF_UNIX, LINUX_STREAM);
    if (fds[0] < 0) { close_socket(native[1]); return fds[0]; }
    fds[1] = install_socket(sockets, native[1], (unsigned)args[1], LINUX_AF_UNIX, LINUX_STREAM);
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
    const char *path = (const char *)bytes + 2;
    if (!*path) return -95;
    int bind = op == GUEST_BIND;
    error = sockets->local_path(bind ? GUEST_LOCAL_BIND : GUEST_LOCAL_CONNECT, object->handle, path, NULL);
    if (!error && bind) strcpy(object->local_name, path);
    return -linux_error(error);
}
#endif

static int poll_handle(NativeSocket handle, short events, int timeout, short *returned) {
    NativePoll query = {.fd = handle, .events = events};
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
    if (returned & POLLOUT) flags |= GUEST_EVENT_OUT;
    if (returned & (POLLERR | POLLNVAL)) flags |= GUEST_EVENT_ERR;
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

#ifndef _WIN32
static ssize_t transfer_packet(const GuestSockets *sockets, SocketObject *socket, void *data, size_t size,
                               struct sockaddr_storage *peer, SocketLength *peer_size,
                               unsigned flags, int writing) {
    int blocking = !(socket->flags & GUEST_EVENT_NONBLOCK) && !(flags & LINUX_MSG_DONTWAIT);
    int mode = flags & LINUX_MSG_PEEK ? MSG_PEEK : 0;
    ssize_t result;
    sockets->unlock();
    for (;;) {
        if (writing) {
            result = sendto(socket->handle, data, size, mode,
                            *peer_size ? (const struct sockaddr *)peer : NULL, *peer_size);
        } else {
            *peer_size = sizeof(*peer);
            result = recvfrom(socket->handle, data, size, mode, (struct sockaddr *)peer, peer_size);
        }
        if (result >= 0) break;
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
    size_t staging_size = writing ? size : GUEST_STREAM_CHUNK;
    unsigned char *staged = malloc(staging_size ? staging_size : 1);
    if (!staged) return -12;
    if (writing && size) memcpy(staged, guest_memory_data(sockets->memory, buffer.value), size);
    ssize_t result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size, (unsigned)flags, writing);
    if (!writing && result >= 0) {
        size_t count = (size_t)result < size ? (size_t)result : size;
        if (guest_memory_prefix(sockets->memory, buffer, count, GUEST_WRITE) != count) result = -14;
        if (result >= 0 && args[4]) {
            int error = write_address(sockets, args[4], args[5], capacity, &peer, NULL);
            if (error) result = error;
        }
        if (result >= 0) {
            if (count) memcpy(guest_memory_data(sockets->memory, buffer.value), staged, count);
            if (!(flags & LINUX_MSG_TRUNC)) result = (ssize_t)count;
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
    ssize_t result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size, (unsigned)flags, writing);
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
            if (!(flags & LINUX_MSG_TRUNC)) result = (ssize_t)received;
        }
    }
    free(staged);
    return result;
}

#endif

static int64_t transfer_guest(const GuestSockets *sockets, GuestFdResource resource, GuestAddress address,
                              size_t size, int writing, unsigned flags) {
#ifndef _WIN32
    SocketObject *socket = resource.metadata;
    if (socket->type == LINUX_DGRAM && size)
        return datagram(sockets, socket, (const uint64_t[6]){0, address.value, size, flags}, writing);
#endif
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
    if (!blocking) return -115;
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
    sockets->unlock();
    for (;;) {
        SocketLength size = sizeof(address);
        handle = accept(listener, (struct sockaddr *)&address, &size);
        if (handle != BAD_SOCKET) break;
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
#ifndef _WIN32
    if (fd >= 0 && object->family == LINUX_AF_UNIX) {
        SocketObject *accepted = guest_fd_get(sockets->files, fd)->metadata;
        strcpy(accepted->local_name, object->local_name);
    }
#endif
    return fd;
}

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
        } else if (!getpeereid(handle, &uid, &gid)) {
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
        case 30: option = SO_ACCEPTCONN; break;
        default: return -92;
        }
    } else if (args[1] == LINUX_TCP && args[2] == 1) {
        level = IPPROTO_TCP;
        option = TCP_NODELAY;
    } else if (args[1] == LINUX_IPV6 && args[2] == 26) {
        level = IPPROTO_IPV6;
        option = IPV6_V6ONLY;
    } else return -92;

    int value;
    if (!reading) {
        if (args[4] < sizeof(value)) return -22;
        int error = read_value(sockets, args[3], &value, sizeof(value));
        if (error) return error;
        return setsockopt(handle, level, option, (const char *)&value, sizeof(value)) ? -linux_error(net_error()) : 0;
    }
    uint32_t capacity;
    int error = output_capacity(sockets, args[4], sizeof(value), &capacity);
    if (error) return error;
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
    case GUEST_BIND: case GUEST_CONNECT:
#ifndef _WIN32
        if (object->family == LINUX_AF_UNIX)
            return local_bind_or_connect(sockets, object, op, args[1], args[2]);
#endif
        error = read_address(sockets, args[1], (uint32_t)args[2], &address, &size);
        if (error) return error;
        if (op == GUEST_CONNECT) return connect_guest(sockets, resource, &address, size);
        return bind(handle, (const struct sockaddr *)&address, size) ? -linux_error(net_error()) : 0;
    case GUEST_LISTEN:
        if (listen(handle, (int)(uint32_t)args[1])) return -linux_error(net_error());
        object->listening = 1;
        return 0;
    case GUEST_ACCEPT4: return accept_guest(sockets, resource, args);
    case GUEST_GETSOCKNAME: case GUEST_GETPEERNAME: {
        uint32_t limit = object->family == LINUX_AF_UNIX ? 2 + GUEST_UNIX_PATH + 1 : LINUX_INET6_BYTES;
        error = output_capacity(sockets, args[2], limit, &capacity);
        if (error) return error;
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
        return socket_option(sockets, object, args, op == GUEST_GETSOCKOPT);
#ifndef _WIN32
    case GUEST_SENDMSG: case GUEST_RECVMSG:
        if (object->type != LINUX_DGRAM) return -95;
        return datagram_message(sockets, object, args, op == GUEST_SENDMSG);
#endif
    case GUEST_SENDTO: case GUEST_RECVFROM: {
        int writing = op == GUEST_SENDTO;
#ifndef _WIN32
        if (object->type == LINUX_DGRAM) return datagram(sockets, object, args, writing);
#endif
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

int64_t guest_socket_operation(const GuestSockets *sockets, GuestOperation op, const uint64_t args[6]) {
    if (op == GUEST_SOCKET) return make_socket(sockets, args[0], args[1], args[2]);
#ifndef _WIN32
    if (op == GUEST_SOCKETPAIR) return make_socketpair(sockets, args);
#endif
    GuestFileDescription *file = guest_fd_acquire(sockets->files, (int)(uint32_t)args[0]);
    if (!file) return -9;
    GuestFdResource resource = *guest_file_resource(file);
    int64_t result = guest_socket_resource(resource) ? socket_operation(sockets, resource, op, args) : -88;
    guest_file_release(file);
    return result;
}
