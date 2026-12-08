// Host network backend for ESP32-S3 (lwIP BSD sockets): implements core/net/host_net.h.
// Linux numbers, sockaddr layouts and errnos at the boundary; lwIP BSD sockets inside.

#include "core/net/host_net.h"
#include "host/esp32/net_wait.h"
#include "core/event/epoll.h"
#include "core/linux_errno.h"
#include "core/net/socket.h"

#include <errno.h>
#include <fcntl.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <unistd.h>

#include "lwip/dns.h"
#include "lwip/ip_addr.h"
#include "lwip/sockets.h"

static int fd_of(KernelHostSocket s) { return (int)(intptr_t)s; }

// ESP-IDF newlib/lwIP errno values differ from Linux (e.g. EINPROGRESS=119 vs 115, EADDRINUSE=112 vs 98).
static int esp32_errno_to_linux(int e) {
    switch (e) {
    case 0: return 0;
    case EPERM: return LINUX_EPERM;
    case ENOENT: return LINUX_ENOENT;
    case EINTR: return LINUX_EINTR;
    case EIO: return LINUX_EIO;
    case EBADF: return LINUX_EBADF;
    case EAGAIN: return LINUX_EAGAIN;
#if defined(EWOULDBLOCK) && EWOULDBLOCK != EAGAIN
    case EWOULDBLOCK: return LINUX_EAGAIN;
#endif
    case ENOMEM: return LINUX_ENOMEM;
    case EACCES: return LINUX_EACCES;
    case EFAULT: return LINUX_EFAULT;
    case EINVAL: return LINUX_EINVAL;
    case EMFILE: return LINUX_EMFILE;
    case ENFILE: return LINUX_ENFILE;
    case EPIPE: return LINUX_EPIPE;
    case ENOSYS: return LINUX_ENOSYS;
    case ENOTSOCK: return LINUX_ENOTSOCK;
    case EDESTADDRREQ: return LINUX_EDESTADDRREQ;
    case EMSGSIZE: return LINUX_EMSGSIZE;
    case EPROTOTYPE: return LINUX_EPROTOTYPE;
    case ENOPROTOOPT: return LINUX_ENOPROTOOPT;
    case EPROTONOSUPPORT: return LINUX_EPROTONOSUPPORT;
    case EOPNOTSUPP: return LINUX_EOPNOTSUPP;
    case EAFNOSUPPORT: return LINUX_EAFNOSUPPORT;
    case EADDRINUSE: return LINUX_EADDRINUSE;
    case EADDRNOTAVAIL: return LINUX_EADDRNOTAVAIL;
    case ENETDOWN: return LINUX_ENETDOWN;
    case ENETUNREACH: return LINUX_ENETUNREACH;
    case ECONNABORTED: return LINUX_ECONNABORTED;
    case ECONNRESET: return LINUX_ECONNRESET;
    case ENOBUFS: return LINUX_ENOBUFS;
    case EISCONN: return LINUX_EISCONN;
    case ENOTCONN: return LINUX_ENOTCONN;
    case ETIMEDOUT: return LINUX_ETIMEDOUT;
    case ECONNREFUSED: return LINUX_ECONNREFUSED;
    case EHOSTUNREACH: return LINUX_EHOSTUNREACH;
    case EALREADY: return LINUX_EALREADY;
    case EINPROGRESS: return LINUX_EINPROGRESS;
    default: return LINUX_EIO;
    }
}

static int failure(void) { return -esp32_errno_to_linux(errno); }

// ---- Address conversion -------------------------------------------------------------------------

static int to_native(const KernelSockaddr *in, uint32_t size, struct sockaddr_storage *out) {
    memset(out, 0, sizeof(*out));
    switch (in->family) {
    case LINUX_AF_INET: {
        if (size < KERNEL_SOCKADDR_IN_SIZE) return -LINUX_EINVAL;
        struct sockaddr_in *a = (void *)out;
        a->sin_len = sizeof(*a);
        a->sin_family = AF_INET;
        memcpy(&a->sin_port, in->in.port, 2);
        memcpy(&a->sin_addr, in->in.address, 4);
        return (int)sizeof(*a);
    }
#if LWIP_IPV6
    case LINUX_AF_INET6: {
        if (size < KERNEL_SOCKADDR_IN6_SIZE) return -LINUX_EINVAL;
        struct sockaddr_in6 *a = (void *)out;
        a->sin6_len = sizeof(*a);
        a->sin6_family = AF_INET6;
        memcpy(&a->sin6_port, in->in6.port, 2);
        a->sin6_flowinfo = in->in6.flowinfo;
        memcpy(&a->sin6_addr, in->in6.address, 16);
        a->sin6_scope_id = in->in6.scope_id;
        return (int)sizeof(*a);
    }
#endif
    default:
        return -LINUX_EAFNOSUPPORT;
    }
}

static uint32_t from_native(const struct sockaddr_storage *in, KernelSockaddr *out) {
    memset(out, 0, sizeof(*out));
    switch (in->ss_family) {
    case AF_INET: {
        const struct sockaddr_in *a = (const void *)in;
        out->in.family = LINUX_AF_INET;
        memcpy(out->in.port, &a->sin_port, 2);
        memcpy(out->in.address, &a->sin_addr, 4);
        return KERNEL_SOCKADDR_IN_SIZE;
    }
#if LWIP_IPV6
    case AF_INET6: {
        const struct sockaddr_in6 *a = (const void *)in;
        out->in6.family = LINUX_AF_INET6;
        memcpy(out->in6.port, &a->sin6_port, 2);
        out->in6.flowinfo = a->sin6_flowinfo;
        memcpy(out->in6.address, &a->sin6_addr, 16);
        out->in6.scope_id = a->sin6_scope_id;
        return KERNEL_SOCKADDR_IN6_SIZE;
    }
#endif
    default:
        return 0;
    }
}

// ---- Socket primitives --------------------------------------------------------------------------

static int esp32_configure(KernelHostSocket s) {
    int fd = fd_of(s);
    int flags = fcntl(fd, F_GETFL, 0);
    if (flags < 0) return failure();
    if (fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return failure();
    return 0;
}

static int esp32_open(unsigned family, unsigned type, KernelHostSocket *out) {
    int domain = -1;
    if (family == LINUX_AF_INET) domain = AF_INET;
#if LWIP_IPV6
    else if (family == LINUX_AF_INET6) domain = AF_INET6;
#endif
    else return -LINUX_EAFNOSUPPORT;

    int socktype = -1;
    if (type == LINUX_STREAM) socktype = SOCK_STREAM;
    else if (type == LINUX_DGRAM) socktype = SOCK_DGRAM;
    else return -LINUX_EPROTONOSUPPORT;

    int fd = socket(domain, socktype, 0);
    if (fd < 0) return failure();
    if (esp32_configure((KernelHostSocket)(intptr_t)fd) < 0) {
        int err = failure();
        close(fd);
        return err;
    }
#if LWIP_IPV6 && defined(IPV6_V6ONLY)
    if (domain == AF_INET6) {
        int off = 0;
        (void)setsockopt(fd, IPPROTO_IPV6, IPV6_V6ONLY, &off, sizeof(off));
    }
#endif
    *out = (KernelHostSocket)(intptr_t)fd;
    return 0;
}

static void esp32_close(KernelHostSocket s) {
    int fd = fd_of(s);
    if (fd >= 0) close(fd);
}

static int esp32_pair(KernelHostSocket out[2]) {
    (void)out;
    return -LINUX_EOPNOTSUPP;
}

static int esp32_bind(KernelHostSocket s, const KernelSockaddr *address, uint32_t size) {
    struct sockaddr_storage native;
    int len = to_native(address, size, &native);
    if (len < 0) return len;
    return bind(fd_of(s), (const struct sockaddr *)&native, (socklen_t)len) < 0 ? failure() : 0;
}

static int esp32_connect(KernelHostSocket s, const KernelSockaddr *address, uint32_t size) {
    struct sockaddr_storage native;
    int len = to_native(address, size, &native);
    if (len < 0) return len;
    if (connect(fd_of(s), (const struct sockaddr *)&native, (socklen_t)len) < 0) return failure();
    return 0;
}

static int esp32_disconnect(KernelHostSocket s) {
    struct sockaddr sa;
    memset(&sa, 0, sizeof(sa));
    sa.sa_len = sizeof(sa);
    sa.sa_family = AF_UNSPEC;
    return connect(fd_of(s), &sa, sizeof(sa)) < 0 ? failure() : 0;
}

static int esp32_listen(KernelHostSocket s, int backlog) {
    return listen(fd_of(s), backlog) < 0 ? failure() : 0;
}

static int esp32_accept(KernelHostSocket s, KernelSockaddr *peer, uint32_t *size, KernelHostSocket *out) {
    struct sockaddr_storage native;
    socklen_t len = sizeof(native);
    int fd = accept(fd_of(s), peer ? (struct sockaddr *)&native : NULL, peer ? &len : NULL);
    if (fd < 0) return failure();
    if (peer && size) *size = from_native(&native, peer);
    *out = (KernelHostSocket)(intptr_t)fd;
    return 0;
}

static int esp32_name(KernelHostSocket s, int peer, unsigned family, KernelSockaddr *out, uint32_t *size) {
    struct sockaddr_storage native;
    socklen_t len = sizeof(native);
    int rc = peer ? getpeername(fd_of(s), (struct sockaddr *)&native, &len)
                  : getsockname(fd_of(s), (struct sockaddr *)&native, &len);
    if (rc < 0) return failure();
    uint32_t n = from_native(&native, out);
    if (!n) {
        memset(out, 0, sizeof(*out));
        if (family == LINUX_AF_INET) {
            out->in.family = LINUX_AF_INET;
            n = KERNEL_SOCKADDR_IN_SIZE;
        } else if (family == LINUX_AF_INET6) {
            out->in6.family = LINUX_AF_INET6;
            n = KERNEL_SOCKADDR_IN6_SIZE;
        } else {
            return -LINUX_EAFNOSUPPORT;
        }
    }
    *size = n;
    return 0;
}

static int esp32_shutdown(KernelHostSocket s, int how) {
    int nhow = how == 0 ? SHUT_RD : how == 1 ? SHUT_WR : SHUT_RDWR;
    return shutdown(fd_of(s), nhow) < 0 ? failure() : 0;
}

static int64_t esp32_send(KernelHostSocket s, const void *data, size_t size, unsigned flags,
                          const KernelSockaddr *to, uint32_t to_size) {
    int nflags = MSG_DONTWAIT;
#ifdef MSG_OOB
    if (flags & LINUX_MSG_OOB) nflags |= MSG_OOB;
#endif
    ssize_t n;
    if (to) {
        struct sockaddr_storage native;
        int len = to_native(to, to_size, &native);
        if (len < 0) return len;
        n = sendto(fd_of(s), data, size, nflags, (const struct sockaddr *)&native, (socklen_t)len);
    } else {
        n = send(fd_of(s), data, size, nflags);
    }
    return n < 0 ? failure() : (int64_t)n;
}

static int64_t esp32_recv(KernelHostSocket s, void *data, size_t size, unsigned flags,
                          KernelSockaddr *from, uint32_t *from_size, KernelTimespec *ts) {
    if (ts) ts->nsec = -1;
    int nflags = MSG_DONTWAIT;
    if (flags & LINUX_MSG_PEEK) nflags |= MSG_PEEK;
#ifdef MSG_OOB
    if (flags & LINUX_MSG_OOB) nflags |= MSG_OOB;
#endif
    struct sockaddr_storage native;
    socklen_t len = sizeof(native);
    ssize_t n = from ? recvfrom(fd_of(s), data, size, nflags, (struct sockaddr *)&native, &len)
                     : recv(fd_of(s), data, size, nflags);
    if (n < 0) return failure();
    if (from && from_size) *from_size = from_native(&native, from);
    return (int64_t)n;
}

// ---- Options ------------------------------------------------------------------------------------

static int translate_option(int level, int name, int *nlevel, int *nname) {
    if (level == LINUX_SOL_SOCKET) {
        *nlevel = SOL_SOCKET;
        switch (name) {
        case LINUX_SO_REUSEADDR: *nname = SO_REUSEADDR; return 0;
        case LINUX_SO_TYPE: *nname = SO_TYPE; return 0;
        case LINUX_SO_ERROR: *nname = SO_ERROR; return 0;
        case LINUX_SO_BROADCAST: *nname = SO_BROADCAST; return 0;
        case LINUX_SO_SNDBUF: *nname = SO_SNDBUF; return 0;
        case LINUX_SO_RCVBUF: *nname = SO_RCVBUF; return 0;
        case LINUX_SO_KEEPALIVE: *nname = SO_KEEPALIVE; return 0;
#ifdef SO_ACCEPTCONN
        case LINUX_SO_ACCEPTCONN: *nname = SO_ACCEPTCONN; return 0;
#endif
        default: return -LINUX_ENOPROTOOPT;
        }
    }
    if (level == LINUX_TCP) {
        *nlevel = IPPROTO_TCP;
        switch (name) {
        case LINUX_TCP_NODELAY: *nname = TCP_NODELAY; return 0;
        default: return -LINUX_ENOPROTOOPT;
        }
    }
#if LWIP_IPV6 && defined(IPV6_V6ONLY)
    if (level == LINUX_IPV6 && name == LINUX_IPV6_V6ONLY) {
        *nlevel = IPPROTO_IPV6;
        *nname = IPV6_V6ONLY;
        return 0;
    }
#endif
    return -LINUX_ENOPROTOOPT;
}

static int esp32_getopt(KernelHostSocket s, int level, int name, int *value) {
    int nlevel = 0, nname = 0;
    int err = translate_option(level, name, &nlevel, &nname);
    if (err) return err;
    int v = 0;
    socklen_t len = sizeof(v);
    if (getsockopt(fd_of(s), nlevel, nname, &v, &len) < 0) return failure();
    if (level == LINUX_SOL_SOCKET && name == LINUX_SO_ERROR) v = esp32_errno_to_linux(v);
    if (level == LINUX_SOL_SOCKET && name == LINUX_SO_TYPE) {
        v = (v == SOCK_STREAM) ? LINUX_STREAM : (v == SOCK_DGRAM) ? LINUX_DGRAM : v;
    }
    *value = v;
    return 0;
}

static int esp32_setopt(KernelHostSocket s, int level, int name, int value) {
    int nlevel = 0, nname = 0;
    int err = translate_option(level, name, &nlevel, &nname);
    if (err) return err;
    return setsockopt(fd_of(s), nlevel, nname, &value, sizeof(value)) < 0 ? failure() : 0;
}

static int esp32_apply(KernelHostSocket s, const KernelSockApply *a) {
    (void)s; (void)a;
    return 0;
}

static int esp32_take_error(KernelHostSocket s) {
    int v = 0;
    socklen_t len = sizeof(v);
    if (getsockopt(fd_of(s), SOL_SOCKET, SO_ERROR, &v, &len) < 0) return failure();
    return esp32_errno_to_linux(v);
}

static int esp32_describe(KernelHostSocket s, unsigned *family, unsigned *type, KernelSocketLinger *linger) {
    (void)s; (void)family; (void)type; (void)linger;
    return -LINUX_ENOSYS;
}

// ---- Readiness & cooperative wait ---------------------------------------------------------------

static int64_t esp32_poll(KernelHostSocket s, uint32_t events) {
    int fd = fd_of(s);
    if (fd < 0 || fd >= FD_SETSIZE) return KERNEL_NET_POLL_NVAL;
    fd_set rfds, wfds, efds;
    FD_ZERO(&rfds);
    FD_ZERO(&wfds);
    FD_ZERO(&efds);
    if (events & (GUEST_EVENT_IN | GUEST_EVENT_RDHUP)) FD_SET(fd, &rfds);
    if (events & GUEST_EVENT_OUT) FD_SET(fd, &wfds);
    FD_SET(fd, &efds);
    struct timeval tv = {0, 0};
    int rc = select(fd + 1, &rfds, &wfds, &efds, &tv);
    if (rc < 0) return errno == EBADF ? KERNEL_NET_POLL_NVAL : failure();
    uint32_t ready = 0;
    if (FD_ISSET(fd, &rfds)) ready |= GUEST_EVENT_IN;
    if (FD_ISSET(fd, &wfds)) ready |= GUEST_EVENT_OUT;
    if (FD_ISSET(fd, &efds)) ready |= GUEST_EVENT_ERR;
    return ready;
}

static void esp32_wait(struct KernelHostWait *w, size_t c, struct KernelThreadBlocker *b, int64_t d) {
    (void)w; (void)c; (void)b; (void)d;
}

int esp32_net_wait(const KernelSchedNative *natives, size_t count, int64_t timeout_us) {
    fd_set rfds, wfds, efds;
    FD_ZERO(&rfds);
    FD_ZERO(&wfds);
    FD_ZERO(&efds);
    int max_fd = -1;

    for (size_t i = 0; i < count; ++i) {
        for (size_t j = 0; j < natives[i].count; ++j) {
            const KernelHostWait *w = &natives[i].waits[j];
            if (!guest_socket_resource(w->resource)) continue;
            KernelHostSocket handle = w->resource.metadata ? guest_socket_handle(w->resource) : w->resource.handle;
            if (handle == KERNEL_HOST_SOCKET_NONE) continue;
            int fd = fd_of(handle);
            if (fd < 0 || fd >= FD_SETSIZE) continue;
            if (w->events & (GUEST_EVENT_IN | GUEST_EVENT_RDHUP)) FD_SET(fd, &rfds);
            if (w->events & GUEST_EVENT_OUT) FD_SET(fd, &wfds);
            FD_SET(fd, &efds);
            if (fd > max_fd) max_fd = fd;
        }
    }
    if (max_fd < 0) return -1;

    if (timeout_us < 0) timeout_us = 0;
    struct timeval tv = {.tv_sec = (time_t)(timeout_us / 1000000), .tv_usec = (suseconds_t)(timeout_us % 1000000)};
    int rc = select(max_fd + 1, &rfds, &wfds, &efds, &tv);
    if (rc <= 0) return 0;

    int woken = 0;
    for (size_t i = 0; i < count; ++i) {
        uint32_t sig = 0;
        for (size_t j = 0; j < natives[i].count; ++j) {
            const KernelHostWait *w = &natives[i].waits[j];
            if (!guest_socket_resource(w->resource)) continue;
            KernelHostSocket handle = w->resource.metadata ? guest_socket_handle(w->resource) : w->resource.handle;
            if (handle == KERNEL_HOST_SOCKET_NONE) continue;
            int fd = fd_of(handle);
            if (fd < 0 || fd >= FD_SETSIZE) continue;
            if (FD_ISSET(fd, &rfds)) sig |= GUEST_EVENT_IN;
            if (FD_ISSET(fd, &wfds)) sig |= GUEST_EVENT_OUT;
            if (FD_ISSET(fd, &efds)) sig |= GUEST_EVENT_ERR;
        }
        if (sig) {
            kernel_blocker_signal(natives[i].blocker, sig);
            ++woken;
        }
    }
    return woken;
}

int esp32_net_dns_server(int index, char *buf, size_t cap) {
    if (!buf || cap < 16 || index < 0 || index >= DNS_MAX_SERVERS) return 0;
    const ip_addr_t *addr = dns_getserver((u8_t)index);
    if (!addr || ip_addr_isany(addr)) return 0;
    if (!ipaddr_ntoa_r(addr, buf, (int)cap)) return 0;
    return buf[0] != '\0';
}

// ---- Queue inspection & socket options ----------------------------------------------------------

static int64_t esp32_queued(KernelHostSocket s) {
    int n = 0;
    if (ioctl(fd_of(s), FIONREAD, &n) < 0) return failure();
    return n < 0 ? 0 : (int64_t)n;
}

static int esp32_stream_fin(KernelHostSocket s) {
    (void)s;
    return 0;
}

static int esp32_stream_end(KernelHostSocket s) {
    unsigned char b = 0;
    ssize_t n = recv(fd_of(s), &b, 1, MSG_PEEK | MSG_DONTWAIT);
    if (n == 0) return 1;
    if (n < 0) {
        int e = esp32_errno_to_linux(errno);
        if (e == LINUX_ECONNRESET) return -LINUX_ECONNRESET;
    }
    return 0;
}

static int esp32_rcvcap(KernelHostSocket s) {
    int v = 0;
    socklen_t len = sizeof(v);
    if (getsockopt(fd_of(s), SOL_SOCKET, SO_RCVBUF, &v, &len) < 0 || v <= 0) return 0;
    return v;
}

static int esp32_linger(KernelHostSocket s, KernelSocketLinger l) {
    struct linger nl = {.l_onoff = l.enabled ? 1 : 0, .l_linger = l.seconds};
    return setsockopt(fd_of(s), SOL_SOCKET, SO_LINGER, &nl, sizeof(nl)) < 0 ? failure() : 0;
}

static int esp32_udprcv(KernelHostSocket s, int requested, int *budget) {
    (void)s; (void)requested; (void)budget;
    return 0;
}

static int esp32_ts(KernelHostSocket s, int enabled, int datagram) {
    (void)s; (void)enabled; (void)datagram;
    return -LINUX_ENOPROTOOPT;
}

const KernelHostNet kernel_host_net = {
    .quirks = KERNEL_NET_RESET_TAKEN,
    .open = esp32_open,
    .configure = esp32_configure,
    .close = esp32_close,
    .pair = esp32_pair,
    .bind = esp32_bind,
    .connect = esp32_connect,
    .disconnect = esp32_disconnect,
    .listen = esp32_listen,
    .accept = esp32_accept,
    .name = esp32_name,
    .shutdown = esp32_shutdown,
    .send = esp32_send,
    .receive = esp32_recv,
    .get_option = esp32_getopt,
    .set_option = esp32_setopt,
    .apply = esp32_apply,
    .take_error = esp32_take_error,
    .describe = esp32_describe,
    .poll = esp32_poll,
    .wait = esp32_wait,
    .stream_queued = esp32_queued,
    .datagram_queued = esp32_queued,
    .stream_fin = esp32_stream_fin,
    .stream_received_fin = esp32_stream_fin,
    .stream_end = esp32_stream_end,
    .receive_capacity = esp32_rcvcap,
    .set_linger = esp32_linger,
    .set_udp_receive_buffer = esp32_udprcv,
    .set_receive_timestamp = esp32_ts,
};
