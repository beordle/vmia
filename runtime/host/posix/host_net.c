// The host's sockets on POSIX (Linux and macOS): the backend of core/net/host_net.h. Linux's
// numbers, layouts and errors at the boundary; BSD sockets inside.
#include "core/net/host_net.h"
#include "host/posix/errno_map.h"
#include "core/event/epoll.h"
#include "core/fd/fd_events.h"
#include "core/net/socket.h"
#include "poll_wait.h"
#include "control_message.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#ifdef __APPLE__
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#if defined(TCP_CONNECTION_INFO) && __has_include(<netinet/tcp_fsm.h>)
#include <netinet/tcp_fsm.h>
#define HAVE_TCP_CONNECTION_STATE
#endif
#endif

static int failure(void) { return -linux_errno_from_posix(errno); }

// ---- Addresses ----------------------------------------------------------------------------------

// A Linux socket address as the host's; its size, or a negative errno.
static int to_native(const KernelSockaddr *in, uint32_t size, struct sockaddr_storage *out) {
    memset(out, 0, sizeof(*out));
    switch (in->family) {
    case LINUX_AF_INET: {
        if (size < KERNEL_SOCKADDR_IN_SIZE) return -LINUX_EINVAL;
        struct sockaddr_in *address = (void *)out;
        address->sin_family = AF_INET;
#ifdef __APPLE__
        address->sin_len = sizeof(*address);
#endif
        memcpy(&address->sin_port, in->in.port, 2);
        memcpy(&address->sin_addr, in->in.address, 4);
        return sizeof(*address);
    }
    case LINUX_AF_INET6: {
        if (size < KERNEL_SOCKADDR_IN6_SIZE) return -LINUX_EINVAL;
        struct sockaddr_in6 *address = (void *)out;
        address->sin6_family = AF_INET6;
#ifdef __APPLE__
        address->sin6_len = sizeof(*address);
#endif
        memcpy(&address->sin6_port, in->in6.port, 2);
        address->sin6_flowinfo = in->in6.flowinfo;
        memcpy(&address->sin6_addr, in->in6.address, 16);
        address->sin6_scope_id = in->in6.scope_id;
        return sizeof(*address);
    }
    case LINUX_AF_UNIX: {
        struct sockaddr_un *address = (void *)out;
        size_t path = size > 2 ? size - 2 : 0;
        if (path > sizeof(address->sun_path)) path = sizeof(address->sun_path);
        address->sun_family = AF_UNIX;
        memcpy(address->sun_path, in->un.path, path);
#ifdef __APPLE__
        address->sun_len = (unsigned char)(offsetof(struct sockaddr_un, sun_path) + path);
#endif
        return (int)(offsetof(struct sockaddr_un, sun_path) + path);
    }
    default: return -LINUX_EAFNOSUPPORT;
    }
}

// The host's socket address as Linux's; its size (0 for a family Linux's guest does not see).
static uint32_t from_native(const struct sockaddr_storage *in, socklen_t size, KernelSockaddr *out) {
    memset(out, 0, sizeof(*out));
    if (in->ss_family == AF_INET) {
        const struct sockaddr_in *address = (const void *)in;
        out->family = LINUX_AF_INET;
        memcpy(out->in.port, &address->sin_port, 2);
        memcpy(out->in.address, &address->sin_addr, 4);
        return KERNEL_SOCKADDR_IN_SIZE;
    }
    if (in->ss_family == AF_INET6) {
        const struct sockaddr_in6 *address = (const void *)in;
        out->family = LINUX_AF_INET6;
        memcpy(out->in6.port, &address->sin6_port, 2);
        out->in6.flowinfo = address->sin6_flowinfo;
        memcpy(out->in6.address, &address->sin6_addr, 16);
        out->in6.scope_id = address->sin6_scope_id;
        return KERNEL_SOCKADDR_IN6_SIZE;
    }
    if (in->ss_family == AF_UNIX) {
        const struct sockaddr_un *address = (const void *)in;
        size_t path = size > offsetof(struct sockaddr_un, sun_path) ? size - offsetof(struct sockaddr_un, sun_path) : 0;
        if (path > sizeof(out->un.path) - 1) path = sizeof(out->un.path) - 1;
        out->family = LINUX_AF_UNIX;
        memcpy(out->un.path, address->sun_path, path);
        return (uint32_t)(2 + path);
    }
    return 0;
}

// ---- Life -------------------------------------------------------------------------------------

static int configure(KernelHostSocket socket) {
    int fd = (int)socket;
    if (fcntl(fd, F_SETFD, FD_CLOEXEC) || fcntl(fd, F_SETFL, O_NONBLOCK)) return failure();
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    if (setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled))) return failure();
#endif
    return 0;
}

static int open_socket(unsigned family, unsigned type, KernelHostSocket *out) {
    int domain = family == LINUX_AF_INET ? AF_INET : family == LINUX_AF_INET6 ? AF_INET6
               : family == LINUX_AF_UNIX ? AF_UNIX : -1;
    if (domain < 0) return -LINUX_EAFNOSUPPORT;
    if (type != LINUX_STREAM && type != LINUX_DGRAM) return -LINUX_ESOCKTNOSUPPORT;
    int protocol = domain == AF_UNIX ? 0 : type == LINUX_DGRAM ? IPPROTO_UDP : IPPROTO_TCP;
    int fd = socket(domain, type == LINUX_DGRAM ? SOCK_DGRAM : SOCK_STREAM, protocol);
    if (fd < 0) return failure();
    if (domain == AF_INET6) {
        int v6only = 0; // Linux's default
        (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    }
    int error = configure((KernelHostSocket)fd);
    if (error) {
        close(fd);
        return error;
    }
    *out = (KernelHostSocket)fd;
    return 0;
}

static void close_socket(KernelHostSocket socket) { close((int)socket); }

static int pair(KernelHostSocket out[2]) {
    int fds[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, fds)) return failure();
    int error = configure((KernelHostSocket)fds[0]);
    if (!error) error = configure((KernelHostSocket)fds[1]);
    if (error) {
        close(fds[0]);
        close(fds[1]);
        return error;
    }
    out[0] = (KernelHostSocket)fds[0];
    out[1] = (KernelHostSocket)fds[1];
    return 0;
}

static int move(KernelHostSocket fresh, KernelHostSocket target) {
    if (dup2((int)fresh, (int)target) < 0) return failure();
    return configure(target);
}

// ---- Connections --------------------------------------------------------------------------------

static int bind_socket(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    struct sockaddr_storage native;
    int length = to_native(address, size, &native);
    if (length < 0) return length;
    return bind((int)socket, (const struct sockaddr *)&native, (socklen_t)length) ? failure() : 0;
}

static int connect_socket(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    struct sockaddr_storage native;
    int length = to_native(address, size, &native);
    if (length < 0) return length;
    return connect((int)socket, (const struct sockaddr *)&native, (socklen_t)length) ? failure() : 0;
}

static int disconnect(KernelHostSocket socket) {
    struct sockaddr unspecified = {.sa_family = AF_UNSPEC};
#ifdef __APPLE__
    unspecified.sa_len = sizeof(unspecified);
#endif
    return connect((int)socket, &unspecified, sizeof(unspecified)) ? failure() : 0;
}

static int listen_socket(KernelHostSocket socket, int backlog) { return listen((int)socket, backlog) ? failure() : 0; }

static int accept_socket(KernelHostSocket socket, KernelSockaddr *peer, uint32_t *size, KernelHostSocket *out) {
    struct sockaddr_storage native;
    socklen_t length = sizeof(native);
    int fd = accept((int)socket, (struct sockaddr *)&native, &length);
    if (fd < 0) return failure();
    if (peer) *size = from_native(&native, length, peer);
    *out = (KernelHostSocket)fd;
    return 0;
}

static int name(KernelHostSocket socket, int peer, unsigned family, KernelSockaddr *out, uint32_t *size) {
    (void)family;
    struct sockaddr_storage native;
    socklen_t length = sizeof(native);
    if (peer ? getpeername((int)socket, (struct sockaddr *)&native, &length)
             : getsockname((int)socket, (struct sockaddr *)&native, &length))
        return failure();
    *size = from_native(&native, length, out);
    return 0;
}

static int shutdown_socket(KernelHostSocket socket, int how) {
    return shutdown((int)socket, how == 0 ? SHUT_RD : how == 1 ? SHUT_WR : SHUT_RDWR) ? failure() : 0;
}

// ---- Data ---------------------------------------------------------------------------------------

static int native_flags(unsigned flags) {
    return (flags & LINUX_MSG_PEEK ? MSG_PEEK : 0) | (flags & LINUX_MSG_OOB ? MSG_OOB : 0);
}

#ifdef __APPLE__
static int connected_destination(int fd, const struct sockaddr *destination, socklen_t size) {
    struct sockaddr_storage peer = {0};
    socklen_t length = sizeof(peer);
    return destination && (destination->sa_family == AF_INET || destination->sa_family == AF_INET6) &&
           !getpeername(fd, (struct sockaddr *)&peer, &length) &&
           length == size && !memcmp(destination, &peer, size);
}
#endif

static int64_t send_data(KernelHostSocket socket, const void *data, size_t size, unsigned flags,
                         const KernelSockaddr *to, uint32_t to_size) {
    int mode = native_flags(flags);
#ifdef MSG_NOSIGNAL
    mode |= MSG_NOSIGNAL; // elsewhere SO_NOSIGPIPE (configure)
#endif
    struct sockaddr_storage native;
    int length = 0;
    if (to) {
        length = to_native(to, to_size, &native);
        if (length < 0) return length;
    }
    ssize_t result = to ? sendto((int)socket, data, size, mode, (const struct sockaddr *)&native, (socklen_t)length)
                        : send((int)socket, data, size, mode);
    if (result >= 0) return result;
    int error = errno;
#ifdef __APPLE__
    // Darwin rejects an explicit address on a connected datagram socket even when it is its peer.
    if (error == EISCONN && to && connected_destination((int)socket, (const struct sockaddr *)&native, (socklen_t)length)) {
        result = send((int)socket, data, size, mode);
        return result < 0 ? failure() : result;
    }
#endif
    return -linux_errno_from_posix(error);
}

static int64_t receive_data(KernelHostSocket socket, void *data, size_t size, unsigned flags, KernelSockaddr *from,
                            uint32_t *from_size, KernelTimespec *timestamp) {
    int mode = native_flags(flags);
    struct sockaddr_storage native;
    socklen_t length = sizeof(native);
    ssize_t result;
#if defined(__linux__) || defined(__APPLE__)
    if (timestamp) {
#ifdef __APPLE__
        typedef struct timeval NativeTimestamp;
        const int type = SCM_TIMESTAMP;
#else
        typedef struct timespec NativeTimestamp;
        const int type = SCM_TIMESTAMPNS;
#endif
        union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(NativeTimestamp))]; } control;
        struct iovec vector = {.iov_base = data, .iov_len = size};
        struct msghdr message = {.msg_name = from ? &native : NULL, .msg_namelen = from ? length : 0,
                                 .msg_iov = &vector, .msg_iovlen = 1,
                                 .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
        result = recvmsg((int)socket, &message, mode);
        if (result < 0) return failure();
        length = message.msg_namelen;
        for (struct cmsghdr *header = posix_control_first(&message); header;
                header = posix_control_next(&message, header)) {
            NativeTimestamp time;
            if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == type &&
                header->cmsg_len == CMSG_LEN(sizeof(time))) {
                memcpy(&time, CMSG_DATA(header), sizeof(time));
#ifdef __APPLE__
                *timestamp = (KernelTimespec){.sec = time.tv_sec, .nsec = (int64_t)time.tv_usec * 1000};
#else
                *timestamp = (KernelTimespec){.sec = time.tv_sec, .nsec = time.tv_nsec};
#endif
                break;
            }
        }
    } else
#endif
    {
        result = from ? recvfrom((int)socket, data, size, mode, (struct sockaddr *)&native, &length)
                      : recv((int)socket, data, size, mode);
        if (result < 0) return failure();
    }
    if (from) *from_size = length ? from_native(&native, length, from) : 0;
    return result;
}

// ---- Options ------------------------------------------------------------------------------------

// The host's level and name of a Linux option; -1 when it has none.
static int native_option(int level, int name, int *native_level) {
    switch (level) {
    case LINUX_SOL_SOCKET:
        *native_level = SOL_SOCKET;
        switch (name) {
        case LINUX_SO_REUSEADDR: return SO_REUSEADDR;
        case LINUX_SO_TYPE: return SO_TYPE;
        case LINUX_SO_BROADCAST: return SO_BROADCAST;
        case LINUX_SO_SNDBUF: return SO_SNDBUF;
        case LINUX_SO_RCVBUF: return SO_RCVBUF;
        case LINUX_SO_KEEPALIVE: return SO_KEEPALIVE;
#ifdef SO_REUSEPORT
        case LINUX_SO_REUSEPORT: return SO_REUSEPORT;
#endif
        case LINUX_SO_ACCEPTCONN: return SO_ACCEPTCONN;
        default: return -1;
        }
    case LINUX_TCP:
        *native_level = IPPROTO_TCP;
        switch (name) {
        case LINUX_TCP_NODELAY: return TCP_NODELAY;
        case LINUX_TCP_MAXSEG: return TCP_MAXSEG;
#if defined(TCP_CORK)
        case LINUX_TCP_CORK: return TCP_CORK;
#elif defined(TCP_NOPUSH)
        case LINUX_TCP_CORK: return TCP_NOPUSH;
#endif
        default: return -1;
        }
    case LINUX_IPV6:
        *native_level = IPPROTO_IPV6;
        return name == LINUX_IPV6_V6ONLY ? IPV6_V6ONLY : -1;
    default: return -1;
    }
}

// SO_SNDBUF and SO_RCVBUF as Linux reads them back: what was asked for, here; Linux's own host
// reports twice that.
static int buffer_option(int level, int name) {
    return level == LINUX_SOL_SOCKET && (name == LINUX_SO_SNDBUF || name == LINUX_SO_RCVBUF);
}

static int get_option(KernelHostSocket socket, int level, int name, int *value) {
    int native_level, option = native_option(level, name, &native_level);
    if (option < 0) return -LINUX_ENOPROTOOPT;
    socklen_t size = sizeof(*value);
    if (getsockopt((int)socket, native_level, option, value, &size)) return failure();
#ifdef __linux__
    if (buffer_option(level, name)) *value /= 2;
#endif
    if (level == LINUX_SOL_SOCKET && name == LINUX_SO_TYPE)
        *value = *value == SOCK_DGRAM ? LINUX_DGRAM : *value == SOCK_STREAM ? LINUX_STREAM : *value;
    return 0;
}

static int set_option(KernelHostSocket socket, int level, int name, int value) {
    int native_level, option = native_option(level, name, &native_level);
    if (option < 0) return -LINUX_ENOPROTOOPT;
    (void)buffer_option;
    return setsockopt((int)socket, native_level, option, &value, sizeof(value)) ? failure() : 0;
}

// The host's address of the guest's interface `ifindex` (sockopt.h): the host's loopback for the
// guest's lo, else whatever interface the host routes by (INADDR_ANY), the guest's other
// interfaces being names of the instance's own.
static void host_interface(const KernelSockApply *apply, struct in_addr *out) {
    static const uint8_t loopback[4] = {127, 0, 0, 1};
    memset(out, 0, sizeof(*out));
    if (apply->ifindex == 1 || apply->local[0] == 127) memcpy(out, loopback, 4);
}

static int apply_option(KernelHostSocket socket, const KernelSockApply *apply) {
    int level = SOL_SOCKET, option = -1, value = apply->value;
    const void *data = &value;
    socklen_t size = sizeof(value);
    struct linger linger;
    struct in_addr address;
    struct ip_mreq request;
#ifdef __APPLE__
    unsigned char byte = (unsigned char)apply->value; // Darwin's IP_MULTICAST_TTL and _LOOP
#endif
    switch (apply->what) {
    case KERNEL_SOCKOPT_APPLY_NONE: return 0;
    case KERNEL_SOCKOPT_APPLY_KEEPALIVE: option = SO_KEEPALIVE; break;
    case KERNEL_SOCKOPT_APPLY_OOBINLINE: option = SO_OOBINLINE; break;
    case KERNEL_SOCKOPT_APPLY_DONTROUTE: option = SO_DONTROUTE; break;
    case KERNEL_SOCKOPT_APPLY_LINGER:
        linger = (struct linger){.l_onoff = apply->value, .l_linger = apply->value2};
#ifdef SO_LINGER_SEC
        option = SO_LINGER_SEC; // Darwin's SO_LINGER counts ticks
#else
        option = SO_LINGER;
#endif
        data = &linger;
        size = sizeof(linger);
        break;
    case KERNEL_SOCKOPT_APPLY_RCVLOWAT: option = SO_RCVLOWAT; break;
    case KERNEL_SOCKOPT_APPLY_PRIORITY:
#ifdef SO_PRIORITY
        option = SO_PRIORITY;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_CORK:
        level = IPPROTO_TCP;
#if defined(TCP_CORK)
        option = TCP_CORK;
#elif defined(TCP_NOPUSH)
        option = TCP_NOPUSH;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPIDLE:
        level = IPPROTO_TCP;
#if defined(TCP_KEEPIDLE)
        option = TCP_KEEPIDLE;
#elif defined(TCP_KEEPALIVE)
        option = TCP_KEEPALIVE; // Darwin's name
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPINTVL:
        level = IPPROTO_TCP;
#ifdef TCP_KEEPINTVL
        option = TCP_KEEPINTVL;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPCNT:
        level = IPPROTO_TCP;
#ifdef TCP_KEEPCNT
        option = TCP_KEEPCNT;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_SYNCNT:
        level = IPPROTO_TCP;
#ifdef TCP_SYNCNT
        option = TCP_SYNCNT;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_LINGER2:
        level = IPPROTO_TCP;
#ifdef TCP_LINGER2
        option = TCP_LINGER2;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_QUICKACK:
        level = IPPROTO_TCP;
#ifdef TCP_QUICKACK
        option = TCP_QUICKACK;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_USER_TIMEOUT:
        level = IPPROTO_TCP;
#if defined(TCP_USER_TIMEOUT)
        option = TCP_USER_TIMEOUT;
#elif defined(TCP_MAXRT) || defined(TCP_RXT_CONNDROPTIME)
        // Seconds, and no way back to the system's own: 0 leaves the host's as it is.
        if (!value) return 0;
        value = (int)(((int64_t)value + 999) / 1000);
#ifdef TCP_MAXRT
        option = TCP_MAXRT;
#else
        option = TCP_RXT_CONNDROPTIME;
#endif
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_IP_TOS: level = IPPROTO_IP, option = IP_TOS; break;
    case KERNEL_SOCKOPT_APPLY_IP_TTL: level = IPPROTO_IP, option = IP_TTL; break;
    case KERNEL_SOCKOPT_APPLY_IP_MULTICAST_TTL: case KERNEL_SOCKOPT_APPLY_IP_MULTICAST_LOOP:
        level = IPPROTO_IP;
        option = apply->what == KERNEL_SOCKOPT_APPLY_IP_MULTICAST_TTL ? IP_MULTICAST_TTL : IP_MULTICAST_LOOP;
#ifdef __APPLE__
        data = &byte;
        size = sizeof(byte);
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_IP_MULTICAST_IF:
        host_interface(apply, &address);
        level = IPPROTO_IP, option = IP_MULTICAST_IF, data = &address, size = sizeof(address);
        break;
    case KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP: case KERNEL_SOCKOPT_APPLY_IP_DROP_MEMBERSHIP:
        memcpy(&request.imr_multiaddr, apply->group, 4);
        host_interface(apply, &request.imr_interface);
        level = IPPROTO_IP;
        option = apply->what == KERNEL_SOCKOPT_APPLY_IP_ADD_MEMBERSHIP ? IP_ADD_MEMBERSHIP : IP_DROP_MEMBERSHIP;
        data = &request, size = sizeof(request);
        break;
    case KERNEL_SOCKOPT_APPLY_IPV6_TCLASS: level = IPPROTO_IPV6, option = IPV6_TCLASS; break;
    }
    if (option < 0) return 0;
    return setsockopt((int)socket, level, option, data, size) ? failure() : 0;
}

static int take_error(KernelHostSocket socket) {
    int value;
    socklen_t size = sizeof(value);
    if (getsockopt((int)socket, SOL_SOCKET, SO_ERROR, &value, &size)) return failure();
    return linux_errno_from_posix(value);
}

#ifdef __linux__
static int tcp_info(KernelHostSocket socket, void *info, uint32_t *size) {
    socklen_t length = *size;
    if (getsockopt((int)socket, IPPROTO_TCP, TCP_INFO, info, &length)) return failure();
    *size = length;
    return 0;
}
#endif

// The effective ids of the peer of a connected Unix socket. getpeereid is the BSD interface;
// Linux reports the same through SO_PEERCRED.
static int peer_owner(KernelHostSocket socket, int *same_user, int *same_group) {
    uid_t uid;
    gid_t gid;
#ifdef SO_PEERCRED
    struct ucred peer;
    socklen_t size = sizeof(peer);
    if (getsockopt((int)socket, SOL_SOCKET, SO_PEERCRED, &peer, &size)) return failure();
    uid = peer.uid;
    gid = peer.gid;
#else
    if (getpeereid((int)socket, &uid, &gid)) return failure();
#endif
    *same_user = uid == geteuid();
    *same_group = gid == getegid();
    return 0;
}

static int describe(KernelHostSocket socket, unsigned *family, unsigned *type, KernelSocketLinger *linger) {
    int fd = (int)socket;
    struct sockaddr_storage address;
    socklen_t size = sizeof(address);
    *family = LINUX_AF_UNIX;
    if (!getsockname(fd, (struct sockaddr *)&address, &size)) {
        if (address.ss_family == AF_INET) *family = LINUX_AF_INET;
        else if (address.ss_family == AF_INET6) *family = LINUX_AF_INET6;
    }
    int kind = SOCK_STREAM;
    size = sizeof(kind);
    (void)getsockopt(fd, SOL_SOCKET, SO_TYPE, &kind, &size);
    *type = kind == SOCK_DGRAM ? LINUX_DGRAM : LINUX_STREAM;
    struct linger value = {0};
    size = sizeof(value);
#if defined(__APPLE__) && defined(SO_LINGER_SEC)
    (void)getsockopt(fd, SOL_SOCKET, SO_LINGER_SEC, &value, &size);
#else
    (void)getsockopt(fd, SOL_SOCKET, SO_LINGER, &value, &size);
#endif
    *linger = (KernelSocketLinger){.enabled = value.l_onoff, .seconds = value.l_linger};
    return 0;
}

// ---- Readiness ----------------------------------------------------------------------------------

static short poll_events(uint32_t events) {
    short native = 0;
    if (events & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM)) native |= POLLIN;
    if (events & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM)) native |= POLLOUT;
#ifdef POLLRDHUP
    if (events & GUEST_EVENT_RDHUP) native |= POLLRDHUP;
#endif
    return native;
}

static uint32_t poll_result(short revents) {
    uint32_t ready = 0;
    if (revents & POLLIN) ready |= GUEST_EVENT_IN;
    if (revents & POLLPRI) ready |= GUEST_EVENT_PRI;
    if (revents & POLLOUT) ready |= GUEST_EVENT_OUT;
    if (revents & POLLERR) ready |= GUEST_EVENT_ERR;
    if (revents & POLLHUP) ready |= GUEST_EVENT_HUP;
    if (revents & POLLNVAL) ready |= KERNEL_NET_POLL_NVAL;
#ifdef POLLRDHUP
    if (revents & POLLRDHUP) ready |= GUEST_EVENT_RDHUP;
#endif
    return ready;
}

static int64_t poll_socket(KernelHostSocket socket, uint32_t events) {
    struct pollfd query = {.fd = (int)socket, .events = poll_events(events)};
    if (poll(&query, 1, 0) < 0) return failure();
    return poll_result(query.revents);
}

// KernelHostNet.wait: slot zero of the poll is the thread's wake pipe (poll_wait.h).
static void wait_sockets(KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker, int64_t deadline_ns) {
    struct pollfd local[9];
    struct pollfd *entries = count < 9 ? local : malloc((count + 1) * sizeof(*entries));
    if (entries)
        for (size_t i = 0; i < count; ++i)
            entries[i + 1] = (struct pollfd){.fd = (int)waits[i].resource.handle, .events = poll_events(waits[i].events)};
    host_posix_poll_wait(entries, (nfds_t)count + 1, blocker, deadline_ns);
    if (entries != local) free(entries);
}

// ---- Queues and the host's own ways ---------------------------------------------------------------

static int64_t stream_queued(KernelHostSocket socket) {
    int bytes;
    return ioctl((int)socket, FIONREAD, &bytes) ? failure() : bytes;
}

static int64_t datagram_queued(KernelHostSocket socket) {
    int bytes;
#ifdef __APPLE__
    socklen_t size = sizeof(bytes);
    return getsockopt((int)socket, SOL_SOCKET, SO_NREAD, &bytes, &size) ? failure() : bytes;
#else
    return ioctl((int)socket, FIONREAD, &bytes) ? failure() : bytes;
#endif
}

static int stream_connection_state(KernelHostSocket socket) {
#ifdef HAVE_TCP_CONNECTION_STATE
    struct tcp_connection_info info;
    socklen_t length = sizeof(info);
    if (!getsockopt((int)socket, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length)) return info.tcpi_state;
#else
    (void)socket;
#endif
    return -1;
}

static int stream_state_saw_fin(int state) {
#ifdef HAVE_TCP_CONNECTION_STATE
    return state == TCPS_CLOSE_WAIT || state == TCPS_CLOSING || state == TCPS_LAST_ACK || state == TCPS_TIME_WAIT;
#else
    (void)state;
    return 0;
#endif
}

static int stream_fin(KernelHostSocket socket) {
    int state = stream_connection_state(socket);
#ifdef HAVE_TCP_CONNECTION_STATE
    if (state == TCPS_CLOSED) return 1;
#endif
    return stream_state_saw_fin(state);
}

static int stream_received_fin(KernelHostSocket socket) {
#ifdef __linux__
    struct tcp_info info;
    socklen_t length = sizeof(info);
    if (getsockopt((int)socket, IPPROTO_TCP, TCP_INFO, &info, &length)) return 0;
    return info.tcpi_state == TCP_CLOSE_WAIT || info.tcpi_state == TCP_CLOSING ||
           info.tcpi_state == TCP_LAST_ACK || info.tcpi_state == TCP_TIME_WAIT;
#else
    return stream_state_saw_fin(stream_connection_state(socket));
#endif
}

static int stream_end(KernelHostSocket socket) {
    char byte;
    ssize_t count = recv((int)socket, &byte, 1, MSG_PEEK);
    if (!count) return 1;
    if (count < 0) return errno == ECONNRESET ? -LINUX_ECONNRESET : 0;
    return stream_state_saw_fin(stream_connection_state(socket));
}

#ifdef __APPLE__
static int udp_has_input(KernelHostSocket socket) {
    int bytes;
    socklen_t length = sizeof(bytes);
    if (!getsockopt((int)socket, SOL_SOCKET, SO_NREAD, &bytes, &length) && bytes > 0) return 1;
    int packets;
    length = sizeof(packets);
    // A datagram with no payload is still one packet.
    return getsockopt((int)socket, SOL_SOCKET, SO_NUMRCVPKT, &packets, &length) || packets > 0;
}

static int udp_poll(KernelHostSocket socket, uint32_t *ready, int take) {
    int error = 0;
    socklen_t length = sizeof(error);
    if (take && getsockopt((int)socket, SOL_SOCKET, SO_ERROR, &error, &length)) error = 0;
    if (!udp_has_input(socket)) *ready &= ~(GUEST_EVENT_IN | GUEST_EVENT_RDNORM);
    return linux_errno_from_posix(error);
}

static int stream_close_wait(KernelHostSocket socket) {
#ifdef HAVE_TCP_CONNECTION_STATE
    return stream_connection_state(socket) == TCPS_CLOSE_WAIT;
#else
    (void)socket;
    return 0;
#endif
}

static int stream_hangup_error(KernelHostSocket socket) {
    char byte;
    ssize_t count = recv((int)socket, &byte, 1, MSG_PEEK);
    if (count <= 0) return count < 0 && errno == ECONNRESET ? LINUX_ECONNRESET : 0;
    // A peek returns queued data before an error. EV_EOF carries the pending socket
    // errno even while the receive queue is still readable.
    int queue = kqueue();
    if (queue < 0) return 0;
    struct kevent change, event;
    const struct timespec now = {0};
    EV_SET(&change, (uintptr_t)socket, EVFILT_READ, EV_ADD, 0, 0, NULL);
    int ready = kevent(queue, &change, 1, &event, 1, &now);
    close(queue);
    return ready == 1 && (event.flags & EV_EOF) && !(event.flags & EV_ERROR)
        ? linux_errno_from_posix((int)event.fflags) : 0;
}
#endif

static int receive_capacity(KernelHostSocket socket) {
    int bytes;
    socklen_t length = sizeof(bytes);
    if (getsockopt((int)socket, SOL_SOCKET, SO_RCVBUF, &bytes, &length)) return 0;
#ifdef __linux__
    bytes /= 2; // Linux includes bookkeeping space in the reported size.
#endif
    return bytes > 0 ? bytes : 0;
}

static int set_linger(KernelHostSocket socket, KernelSocketLinger linger) {
    int name = SO_LINGER;
#if defined(__APPLE__) && defined(SO_LINGER_SEC)
    // Darwin stores linger in signed short kernel ticks. Saturate before conversion.
    struct clockinfo clock = {0};
    size_t size = sizeof(clock);
    if (sysctlbyname("kern.clockrate", &clock, &size, NULL, 0) || clock.hz <= 0) clock.hz = (int)sysconf(_SC_CLK_TCK);
    if (clock.hz <= 0) return -LINUX_EIO;
    int maximum = SHRT_MAX / clock.hz;
    if (linger.seconds > maximum) linger.seconds = maximum;
    name = SO_LINGER_SEC;
#endif
    const struct linger option = {.l_onoff = linger.enabled, .l_linger = linger.seconds};
    return setsockopt((int)socket, SOL_SOCKET, name, &option, sizeof(option)) ? failure() : 0;
}

static int set_udp_receive_buffer(KernelHostSocket socket, int requested, int *budget) {
    int bytes = requested;
#ifdef __APPLE__
    if (requested >= 0) {
        // XNU charges the source address and ancillary data against the high-water mark.
        // Leave room for the address and arrival timestamp in addition to the guest budget.
        const int metadata = sizeof(struct sockaddr_storage) + CMSG_SPACE(sizeof(struct timeval));
        bytes = *budget < INT_MAX - metadata ? *budget + metadata : INT_MAX;
    }
#endif
    int result = setsockopt((int)socket, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes));
#ifdef __APPLE__
    // A large request can fit the host limit before adding Linux's accounting allowance.
    if (result && errno == ENOBUFS && requested > 0 && bytes != requested)
        result = setsockopt((int)socket, SOL_SOCKET, SO_RCVBUF, &requested, sizeof(requested));
#endif
    if (result) return failure();
#ifdef __linux__
    socklen_t size = sizeof(bytes);
    if (!getsockopt((int)socket, SOL_SOCKET, SO_RCVBUF, &bytes, &size) && bytes > 0) *budget = bytes;
#endif
    return 0;
}

static int set_receive_timestamp(KernelHostSocket socket, int enabled, int datagram) {
#ifdef __linux__
    (void)datagram;
    return setsockopt((int)socket, SOL_SOCKET, SO_TIMESTAMPNS, &enabled, sizeof(enabled)) ? failure() : 0;
#elif defined(__APPLE__)
    if (!datagram) return -LINUX_ENOPROTOOPT;
    return setsockopt((int)socket, SOL_SOCKET, SO_TIMESTAMP, &enabled, sizeof(enabled)) ? failure() : 0;
#else
    (void)socket;
    (void)enabled;
    (void)datagram;
    return -LINUX_ENOPROTOOPT;
#endif
}

const KernelHostNet kernel_host_net = {
    .quirks = KERNEL_NET_REUSEADDR_LINUX | KERNEL_NET_FORK_COPIES
#ifdef POLLRDHUP
            | KERNEL_NET_POLL_RDHUP
#endif
#ifdef __APPLE__
            | KERNEL_NET_RESET_TAKEN | KERNEL_NET_IO_TAKES_ERROR | KERNEL_NET_HANGUP_NEEDS_READ
#endif
    ,
    .open = open_socket,
    .configure = configure,
    .close = close_socket,
    .pair = pair,
    .move = move,
    .bind = bind_socket,
    .connect = connect_socket,
    .disconnect = disconnect,
    .listen = listen_socket,
    .accept = accept_socket,
    .name = name,
    .shutdown = shutdown_socket,
    .send = send_data,
    .receive = receive_data,
    .get_option = get_option,
    .set_option = set_option,
    .apply = apply_option,
    .take_error = take_error,
#ifdef __linux__
    .tcp_info = tcp_info,
#endif
    .peer_owner = peer_owner,
    .describe = describe,
    .poll = poll_socket,
    .wait = wait_sockets,
    .stream_queued = stream_queued,
    .datagram_queued = datagram_queued,
    .stream_fin = stream_fin,
    .stream_received_fin = stream_received_fin,
    .stream_end = stream_end,
#ifdef __APPLE__
    .stream_hangup_error = stream_hangup_error,
    .stream_close_wait = stream_close_wait,
    .udp_poll = udp_poll,
    .udp_has_input = udp_has_input,
#endif
    .receive_capacity = receive_capacity,
    .set_linger = set_linger,
    .set_udp_receive_buffer = set_udp_receive_buffer,
    .set_receive_timestamp = set_receive_timestamp,
};
