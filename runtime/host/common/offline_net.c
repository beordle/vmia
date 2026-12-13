// The sockets of a host with no network (offline_net.h).

#include "host/common/offline_net.h"

#include "core/event/epoll.h"
#include "core/linux_errno.h"

#include <string.h>

HostOfflineSocket *host_offline_net_socket(HostOfflineNet *net, KernelHostSocket socket) {
    if (!host_offline_net_owns(net, socket)) return NULL;
    HostOfflineSocket *s = &net->sockets[host_offline_net_index(net, socket)];
    return __atomic_load_n(&s->used, __ATOMIC_ACQUIRE) == 1 ? s : NULL; // -1: being claimed or let go
}

int host_offline_net_local(const KernelSockaddr *address, uint32_t size, int any) {
    static const uint8_t zero[16], mapped[12] = {[10] = 0xff, [11] = 0xff};
    if (address->family == LINUX_AF_INET && size >= KERNEL_SOCKADDR_IN_SIZE)
        return address->in.address[0] == 127 || (any && !memcmp(address->in.address, zero, 4));
    if (address->family != LINUX_AF_INET6 || size < KERNEL_SOCKADDR_IN6_SIZE) return 0;
    const uint8_t *a = address->in6.address;
    if (!memcmp(a, zero, 15)) return a[15] == 1 || (any && a[15] == 0);
    return !memcmp(a, mapped, 12) && a[12] == 127;
}

int host_offline_net_open(HostOfflineNet *net, unsigned family, unsigned type, KernelHostSocket *out) {
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (type != LINUX_STREAM && type != LINUX_DGRAM) return -LINUX_ESOCKTNOSUPPORT;
    for (size_t index = 0; index < HOST_OFFLINE_SOCKETS; ++index) {
        HostOfflineSocket *s = &net->sockets[index];
        int free = 0;
        // Taken whole by one thread: the slot is the claimer's until it publishes the socket.
        if (!__atomic_compare_exchange_n(&s->used, &free, -1, 0, __ATOMIC_ACQ_REL, __ATOMIC_RELAXED)) continue;
        *s = (HostOfflineSocket){.used = -1, .family = family, .type = type};
        __atomic_store_n(&s->used, 1, __ATOMIC_RELEASE);
        *out = net->base + index;
        return 0;
    }
    return -LINUX_EMFILE;
}

int host_offline_net_configure(HostOfflineNet *net, KernelHostSocket socket) {
    return host_offline_net_socket(net, socket) ? 0 : -LINUX_EBADF;
}

void host_offline_net_close(HostOfflineNet *net, KernelHostSocket socket) {
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return;
    __atomic_store_n(&s->used, -1, __ATOMIC_RELAXED);
    *s = (HostOfflineSocket){.used = -1};
    __atomic_store_n(&s->used, 0, __ATOMIC_RELEASE);
}

int host_offline_net_bind(HostOfflineNet *net, KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    if (s->bound) return -LINUX_EINVAL;
    if (!host_offline_net_local(address, size, 1)) return -LINUX_EADDRNOTAVAIL;
    s->bound = 1;
    memcpy(&s->address, address, size < sizeof(s->address) ? size : sizeof(s->address));
    return 0;
}

int host_offline_net_connect(HostOfflineNet *net, KernelHostSocket socket, const KernelSockaddr *address,
                             uint32_t size) {
    if (!host_offline_net_socket(net, socket)) return -LINUX_EBADF;
    return host_offline_net_local(address, size, 0) ? -LINUX_ECONNREFUSED : -LINUX_ENETUNREACH;
}

int host_offline_net_disconnect(HostOfflineNet *net, KernelHostSocket socket) {
    return host_offline_net_socket(net, socket) ? 0 : -LINUX_EBADF;
}

int host_offline_net_listen(HostOfflineNet *net, KernelHostSocket socket, int backlog) {
    (void)backlog;
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    if (s->type != LINUX_STREAM) return -LINUX_EOPNOTSUPP;
    s->listening = 1; // on its address, or the wildcard's port 0 as Linux's autobind
    return 0;
}

// Nothing connects from outside: no connection waits.
int host_offline_net_accept(HostOfflineNet *net, KernelHostSocket socket, KernelSockaddr *peer, uint32_t *size,
                            KernelHostSocket *out) {
    (void)peer, (void)size, (void)out;
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    return s->listening ? -LINUX_EAGAIN : -LINUX_EINVAL;
}

// What it is bound to, else the wildcard of its family, port 0, as Linux's. It has no peer.
int host_offline_net_name(HostOfflineNet *net, KernelHostSocket socket, int peer, unsigned family,
                          KernelSockaddr *out, uint32_t *size) {
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    memset(out, 0, sizeof(*out));
    out->family = (uint16_t)family;
    *size = family == LINUX_AF_INET6 ? KERNEL_SOCKADDR_IN6_SIZE : KERNEL_SOCKADDR_IN_SIZE;
    if (peer) return -LINUX_ENOTCONN;
    if (s->bound) {
        *out = s->address;
        *size = out->family == LINUX_AF_INET6 ? KERNEL_SOCKADDR_IN6_SIZE : KERNEL_SOCKADDR_IN_SIZE;
    }
    return 0;
}

int host_offline_net_shutdown(HostOfflineNet *net, KernelHostSocket socket, int how) {
    (void)how;
    return host_offline_net_socket(net, socket) ? -LINUX_ENOTCONN : -LINUX_EBADF;
}

int64_t host_offline_net_send(HostOfflineNet *net, KernelHostSocket socket, const void *data, size_t size,
                              unsigned flags, const KernelSockaddr *to, uint32_t to_size) {
    (void)data, (void)size, (void)flags, (void)to_size;
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    return to ? -LINUX_ENETUNREACH : s->type == LINUX_STREAM ? -LINUX_EPIPE : -LINUX_EDESTADDRREQ;
}

int64_t host_offline_net_receive(HostOfflineNet *net, KernelHostSocket socket, void *data, size_t size,
                                 unsigned flags, KernelSockaddr *from, uint32_t *from_size, KernelTimespec *timestamp) {
    (void)data, (void)size, (void)flags, (void)from, (void)from_size, (void)timestamp;
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    return s->type == LINUX_STREAM ? -LINUX_ENOTCONN : -LINUX_EAGAIN;
}

int host_offline_net_get_option(HostOfflineNet *net, KernelHostSocket socket, int level, int name, int *value) {
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    for (unsigned i = 0; i < s->option_count; ++i)
        if (s->options[i].level == level && s->options[i].name == name) {
            *value = s->options[i].value;
            return 0;
        }
    *value = 0;
    return 0;
}

int host_offline_net_set_option(HostOfflineNet *net, KernelHostSocket socket, int level, int name, int value) {
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    unsigned i = 0;
    while (i < s->option_count && !(s->options[i].level == level && s->options[i].name == name)) ++i;
    if (i == HOST_OFFLINE_OPTIONS) return -LINUX_ENOBUFS;
    if (i == s->option_count) ++s->option_count;
    s->options[i].level = level, s->options[i].name = name, s->options[i].value = value;
    return 0;
}

int host_offline_net_apply(HostOfflineNet *net, KernelHostSocket socket, const KernelSockApply *apply) {
    (void)apply;
    return host_offline_net_socket(net, socket) ? 0 : -LINUX_EBADF;
}

int host_offline_net_take_error(HostOfflineNet *net, KernelHostSocket socket) {
    return host_offline_net_socket(net, socket) ? 0 : -LINUX_EBADF;
}

int host_offline_net_describe(HostOfflineNet *net, KernelHostSocket socket, unsigned *family, unsigned *type,
                              KernelSocketLinger *linger) {
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return -LINUX_EBADF;
    *family = s->family, *type = s->type, *linger = (KernelSocketLinger){0};
    return 0;
}

int64_t host_offline_net_poll(HostOfflineNet *net, KernelHostSocket socket, uint32_t events) {
    HostOfflineSocket *s = host_offline_net_socket(net, socket);
    if (!s) return KERNEL_NET_POLL_NVAL;
    return s->listening ? 0 : events & GUEST_EVENT_OUT;
}

int64_t host_offline_net_stream_queued(HostOfflineNet *net, KernelHostSocket socket) {
    return host_offline_net_socket(net, socket) ? 0 : -LINUX_EBADF;
}

int64_t host_offline_net_datagram_queued(HostOfflineNet *net, KernelHostSocket socket) {
    return host_offline_net_socket(net, socket) ? 0 : -LINUX_EBADF;
}

int host_offline_net_set_linger(HostOfflineNet *net, KernelHostSocket socket, KernelSocketLinger linger) {
    (void)linger;
    return host_offline_net_socket(net, socket) ? 0 : -LINUX_EBADF;
}

int host_offline_net_set_udp_receive_buffer(HostOfflineNet *net, KernelHostSocket socket, int requested, int *budget) {
    (void)requested, (void)budget;
    return host_offline_net_socket(net, socket) ? 0 : -LINUX_EBADF;
}
