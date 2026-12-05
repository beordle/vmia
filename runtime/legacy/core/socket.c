#ifdef __linux__
#define _GNU_SOURCE
#endif
#include "socket.h"
#include "dns.h"
#include "egress.h"
#include "errno_map.h"
#include "file_io.h"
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

typedef struct {
    NativeSocket handle;
    unsigned flags, family, type;
    int listening;
    int connecting;
    int cached_reuseport;
    int cached_sndbuf;
    int cached_rcvbuf;
    int cached_v6only;
    int passcred;
    SocketLength proxy_peer_size;
    struct sockaddr_storage proxy_peer;
    VmiaEgressDial proxy_dial;
    int proxy_error_read;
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

static void close_guest_socket(GuestFdResource resource) {
    SocketObject *socket = resource.metadata;
    close_socket(socket->handle);
    free(socket);
}

#ifdef _WIN32
typedef struct {
    SocketObject socket;
    WSAPROTOCOL_INFOW protocol;
} ForkSocket;

static int initialize_winsock(void) {
    static int ready;
    if (ready) return 0;
    WSADATA data;
    int error = WSAStartup(MAKEWORD(2, 2), &data);
    if (error) return -linux_error(error);
    ready = 1;
    return 0;
}

size_t guest_socket_fork_bytes(void) {
    return sizeof(ForkSocket);
}

int guest_socket_fork_save(GuestFdResource resource, uint32_t child, void *data) {
    ForkSocket saved = {.socket = *(const SocketObject *)resource.metadata};
    if (vmia_egress_events(&saved.socket.proxy_dial)) return -LINUX_EBUSY;
    if (WSADuplicateSocketW(saved.socket.handle, child, &saved.protocol)) return -linux_error(net_error());
    memcpy(data, &saved, sizeof(saved));
    return 0;
}

int guest_socket_fork_restore(const void *data, GuestFdResource *resource) {
    int error = initialize_winsock();
    if (error) return error;
    ForkSocket saved;
    memcpy(&saved, data, sizeof(saved));
    SocketObject *socket = malloc(sizeof(*socket));
    if (!socket) return -LINUX_ENOMEM;
    SOCKET handle = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO,
                               &saved.protocol, 0, WSA_FLAG_OVERLAPPED);
    if (handle == BAD_SOCKET) { free(socket); return -linux_error(net_error()); }
    if (!SetHandleInformation((HANDLE)handle, HANDLE_FLAG_INHERIT, 0)) {
        closesocket(handle);
        free(socket);
        return -LINUX_EIO;
    }
    *socket = saved.socket;
    socket->handle = handle;
    *resource = (GuestFdResource){.metadata = socket, .kind = GUEST_FILE_SOCKET, .close = close_guest_socket};
    return 0;
}
#endif

int guest_socket_fcntl(GuestFdResource resource, unsigned command, uint64_t value) {
    SocketObject *socket = resource.metadata;
    if (command == 3) return 2 | (socket->flags & GUEST_EVENT_NONBLOCK);
    if (command != 4) return -22;
    socket->flags = (socket->flags & ~GUEST_EVENT_NONBLOCK) | (value & GUEST_EVENT_NONBLOCK);
    return 0;
}

static int read_value(const GuestSockets *sockets, uint64_t address, void *value, size_t size) {
    if (guest_memory_access_prefix(sockets->memory, (GuestAddress){address}, size, GUEST_READ) != size) return -14;
    if (size) memcpy(value, guest_memory_data(sockets->memory, address), size);
    return 0;
}

static int writable(const GuestSockets *sockets, uint64_t address, size_t size) {
    return guest_memory_access_prefix(sockets->memory, (GuestAddress){address}, size, GUEST_WRITE) == size;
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
    struct sockaddr_storage translated_peer = *native;
    vmia_dns_peer((struct sockaddr *)&translated_peer, sizeof(translated_peer));
    native = &translated_peer;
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
    // A received socket can already be disconnected. Use MSG_NOSIGNAL on send
    // where available, since Darwin rejects SO_NOSIGPIPE on such sockets.
#if defined(SO_NOSIGPIPE) && !defined(MSG_NOSIGNAL)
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
    int error = initialize_winsock();
    if (error) return error;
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
    if (poll_socket(&query, 1, timeout) < 0) return -linux_error(net_error());
    *returned = query.revents;
    return 0;
}

short guest_socket_connect_events(GuestFdResource resource) {
    const SocketObject *socket = resource.metadata;
    return vmia_egress_events(&socket->proxy_dial);
}

int guest_socket_connect_timeout(GuestFdResource resource) {
    const SocketObject *socket = resource.metadata;
    return vmia_egress_remaining(&socket->proxy_dial);
}

int guest_socket_uses_proxy(GuestFdResource resource) {
    return guest_socket_resource(resource) && ((const SocketObject *)resource.metadata)->proxy_peer_size != 0;
}

uint32_t guest_socket_poll(GuestFdResource resource, uint32_t events) {
    SocketObject *object = resource.metadata;
    if (object->proxy_peer_size) {
        int connected = vmia_egress_step((uintptr_t)object->handle, &object->proxy_dial);
        if (connected == -LINUX_EINPROGRESS) return 0;
        if (connected) return GUEST_EVENT_ERR | GUEST_EVENT_OUT | GUEST_EVENT_HUP;
    }
    short returned = 0;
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
    short events = 0;
    int error = poll_handle(handle, writing ? POLLOUT : POLLIN, -1, &events);
    return error ? error : events & POLLNVAL ? -9 : 0;
}

static int finish_proxy_connect(const GuestSockets *sockets, SocketObject *object, int blocking) {
    if (!object->proxy_peer_size) return 0;
    uintptr_t handle = (uintptr_t)object->handle;
    int result = vmia_egress_step(handle, &object->proxy_dial);
    while (blocking && result == -LINUX_EINPROGRESS) {
        short events = vmia_egress_events(&object->proxy_dial);
        int milliseconds = vmia_egress_remaining(&object->proxy_dial);
        sockets->unlock();
        result = vmia_egress_wait(handle, events, milliseconds);
        sockets->lock();
        if (result < 0) return result;
        result = vmia_egress_step(handle, &object->proxy_dial);
    }
    return result;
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
    int connected = finish_proxy_connect(sockets, object, blocking);
    if (connected) return connected == -LINUX_EINPROGRESS ? -LINUX_EAGAIN : connected;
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
#ifdef MSG_NOSIGNAL
    if (writing) mode |= MSG_NOSIGNAL;
#endif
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
    if (guest_memory_access_prefix(sockets->memory, buffer, size, access) != size) return -14;

    struct sockaddr_storage peer = {0};
    SocketLength peer_size = 0;
    uint32_t capacity = 0;
    if (args[4]) {
        int error;
        if (writing) {
            if (args[5] > sizeof(peer)) return -22;
            error = read_address(sockets, args[4], (uint32_t)args[5], &peer, &peer_size);
            if (!error) error = vmia_egress_datagram((struct sockaddr *)&peer, peer_size);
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
    int64_t result = transfer_packet(sockets, socket, staged, staging_size, &peer, &peer_size, (unsigned)flags, writing);
    if (!writing && result >= 0) {
        size_t count = (size_t)result < size ? (size_t)result : size;
        if (guest_memory_access_prefix(sockets->memory, buffer, count, GUEST_WRITE) != count) result = -14;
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
            if (!error) error = vmia_egress_datagram((struct sockaddr *)&peer, peer_size);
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
        if (guest_memory_access_prefix(sockets->memory, vector->base, length, writing ? GUEST_READ : GUEST_WRITE) != length)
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

static int64_t stream_message(const GuestSockets *sockets, GuestFdResource resource,
                              const uint64_t args[6], int writing) {
    enum { MAX_VECTORS = 1024, LINUX_MSG_CMSG_CLOEXEC = 0x40000000u };
    unsigned allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK | LINUX_MSG_CMSG_CLOEXEC);
    if (args[2] & ~(uint64_t)allowed) return -LINUX_EOPNOTSUPP;
    GuestSocketMessage message;
    int error = read_value(sockets, args[1], &message, sizeof(message));
    if (error) return error;
    if (!writing && !writable(sockets, args[1], sizeof(message))) return -LINUX_EFAULT;
    if (writing && message.control_length) return -LINUX_EOPNOTSUPP;
    if (message.vector_count > MAX_VECTORS) return -LINUX_EMSGSIZE;
    GuestIOVec vectors[MAX_VECTORS];
    size_t count = (size_t)message.vector_count;
    error = read_value(sockets, message.vectors, vectors, count * sizeof(*vectors));
    if (error) return error;
    size_t remaining = GUEST_STREAM_CHUNK;
    for (size_t index = 0; index < count && remaining; ++index) {
        size_t length = vectors[index].length < remaining ? (size_t)vectors[index].length : remaining;
        unsigned perms = writing ? GUEST_READ : GUEST_WRITE;
        if (guest_memory_access_prefix(sockets->memory, vectors[index].base, length, perms) != length)
            return -LINUX_EFAULT;
        remaining -= length;
    }
    SocketTransfer context = {sockets, (unsigned)args[2]};
    if (writing) return guest_stream_writev(sockets->memory, resource, vectors, count, transfer, &context);
    int64_t result = guest_stream_readv(sockets->memory, resource, vectors, count, transfer, &context);
    if (result >= 0) {
        if (!writable(sockets, args[1], sizeof(message))) return -LINUX_EFAULT;
        message.name_length = 0;
        message.control_length = 0;
        message.flags = 0;
        memcpy(guest_memory_data(sockets->memory, args[1]), &message, sizeof(message));
    }
    return result;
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
    if (object->proxy_peer_size) {
        int status = finish_proxy_connect(sockets, object, 0);
        if (status == -LINUX_EINPROGRESS) return -LINUX_EALREADY;
        return status ? status : -LINUX_EISCONN;
    }
    if (object->type == LINUX_STREAM && vmia_egress_proxy() &&
        !vmia_egress_local((const struct sockaddr *)address, size)) {
        object->proxy_peer = *address;
        object->proxy_peer_size = size;
        int family = object->family == LINUX_AF_INET ? AF_INET : AF_INET6;
        int status = vmia_egress_begin((uintptr_t)handle, family, (const struct sockaddr *)address,
                                       size, &object->proxy_dial, 10000);
        if (status && status != -LINUX_EINPROGRESS && !object->proxy_dial.error) {
            object->proxy_peer_size = 0;
            return status;
        }
        return status == -LINUX_EINPROGRESS && blocking ? finish_proxy_connect(sockets, object, 1) : status;
    }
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
#ifndef __linux__
        uid_t uid;
        gid_t gid;
#endif
        if (socket->pair_creator) {
            credentials.pid = socket->pair_creator;
            credentials.uid = GUEST_DEFAULT_UID;
            credentials.gid = GUEST_DEFAULT_GID;
#ifdef __linux__
        } else {
            struct ucred peer;
            socklen_t size = sizeof(peer);
            if (getsockopt(handle, SOL_SOCKET, SO_PEERCRED, &peer, &size)) return -linux_error(errno);
            credentials.uid = peer.uid == geteuid() ? GUEST_DEFAULT_UID : 65534;
#else
        } else if (!getpeereid(handle, &uid, &gid)) {
            // Pathname connections use the broker on the host, so the native
            // peer PID is not a stable guest identity. PID 0 denotes unmapped.
            // The instance has a fixed guest identity, including in fakeroot mode.
            credentials.uid = uid == geteuid() ? guest_effective_uid() : 65534;
            credentials.gid = gid == getegid() ? guest_effective_gid() : 65534;
        } else if (errno != ENOTCONN) {
            return -linux_error(errno);
#endif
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
    if (level == SOL_SOCKET && option == SO_ERROR && socket->proxy_peer_size) {
        int connected = finish_proxy_connect(sockets, socket, 0);
        value = connected == -LINUX_EINPROGRESS || socket->proxy_error_read ? 0 : -connected;
        if (value) socket->proxy_error_read = 1;
        return write_output(sockets, args[3], args[4], capacity, &value, sizeof(value));
    }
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
    case GUEST_BIND: case GUEST_CONNECT:
#ifndef _WIN32
        if (object->family == LINUX_AF_UNIX)
            return local_bind_or_connect(sockets, object, op, args[1], args[2]);
#endif
        error = read_address(sockets, args[1], (uint32_t)args[2], &address, &size);
        if (error) return error;
        if (op == GUEST_CONNECT) {
            error = object->type == LINUX_DGRAM ? vmia_egress_datagram((struct sockaddr *)&address, size) :
                                                 vmia_dns_route((struct sockaddr *)&address, size);
            return error ? error : connect_guest(sockets, resource, &address, size);
        }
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
        if (op == GUEST_GETPEERNAME && object->proxy_peer_size) {
            if (finish_proxy_connect(sockets, object, 0)) return -LINUX_ENOTCONN;
            return write_address(sockets, args[1], args[2], capacity, &object->proxy_peer, NULL);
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
        return socket_option(sockets, object, args, op == GUEST_GETSOCKOPT);
    case GUEST_SENDMSG: case GUEST_RECVMSG:
        if (object->type == LINUX_DGRAM) return datagram_message(sockets, object, args, op == GUEST_SENDMSG);
        if (object->family == LINUX_AF_UNIX) return -LINUX_EOPNOTSUPP;
        return stream_message(sockets, resource, args, op == GUEST_SENDMSG);
    case GUEST_SENDTO: case GUEST_RECVFROM: {
        int writing = op == GUEST_SENDTO;
        if (object->type == LINUX_DGRAM) return datagram(sockets, object, args, writing);
        uint64_t flags = args[3];
        unsigned allowed = LINUX_MSG_DONTWAIT | (writing ? LINUX_MSG_NOSIGNAL : LINUX_MSG_PEEK);
        if (flags & ~((uint64_t)allowed)) return -95;
        if (writing && args[4]) {
            uint32_t length = (uint32_t)args[5];
            if (length > sizeof(struct sockaddr_storage)) return -22;
            if (guest_memory_access_prefix(sockets->memory, (GuestAddress){args[4]}, length, GUEST_READ) != length)
                return -14;
        }
        GuestAddress buffer = {args[1]};
        size_t size = args[2] > GUEST_STREAM_CHUNK ? GUEST_STREAM_CHUNK : args[2];
        if (guest_memory_access_prefix(sockets->memory, buffer, size, writing ? GUEST_READ : GUEST_WRITE) != size) return -14;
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
        if (guest_memory_access_prefix(sockets->memory, (GuestAddress){args[1]}, len, GUEST_READ) != len)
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
        if (guest_memory_access_prefix(sockets->memory, (GuestAddress){args[1]}, len, GUEST_WRITE) != len)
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
            if (guest_memory_access_prefix(sockets->memory, vecs[i].base, (size_t)vecs[i].length,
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
