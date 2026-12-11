#pragma once

// Shared BSD-socket / Winsock2 sockaddr conversion helpers for host/posix and host/win32.
// Caller must include the platform socket headers (<netinet/in.h> or <ws2tcpip.h>) before this file.

#include "core/linux_errno.h"
#include "core/net/dialer.h"
#include "core/net/host_net.h"

#include <stdint.h>
#include <string.h>

// Converts a Linux KernelSockaddr into a native sockaddr_storage.
// Returns the native address length on success, or a negative Linux errno.
static inline int host_sockaddr_to_native(const KernelSockaddr *in, uint32_t size, struct sockaddr_storage *out) {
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
        return (int)sizeof(*address);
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
        return (int)sizeof(*address);
    }
    default: return -LINUX_EAFNOSUPPORT;
    }
}

// Converts a native sockaddr_storage into a Linux KernelSockaddr.
// Returns the Linux sockaddr size, or 0 for an unsupported family.
static inline uint32_t host_sockaddr_from_native(const struct sockaddr_storage *in, KernelSockaddr *out) {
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
    return 0;
}

// Converts a KernelNetEndpoint into a native sockaddr_storage for dial_connect().
// Returns the native address length on success, or a negative Linux errno.
static inline int host_net_endpoint_to_native(unsigned guest_family, const KernelNetEndpoint *server,
                                              struct sockaddr_storage *out) {
    enum { HOST_GUEST_AF_INET6 = 10 };
    memset(out, 0, sizeof(*out));
    int size;
    if (guest_family != HOST_GUEST_AF_INET6) {
        if (server->family != KERNEL_NET_INET) return -LINUX_EAFNOSUPPORT;
        struct sockaddr_in *in = (void *)out;
        in->sin_family = AF_INET;
        in->sin_port = htons(server->port);
        memcpy(&in->sin_addr, server->address, 4);
        size = (int)sizeof(*in);
    } else {
        struct sockaddr_in6 *in = (void *)out;
        in->sin6_family = AF_INET6;
        in->sin6_port = htons(server->port);
        uint8_t *bytes = (uint8_t *)&in->sin6_addr;
        if (server->family == KERNEL_NET_INET) {
            bytes[10] = bytes[11] = 0xff;
            memcpy(bytes + 12, server->address, 4);
        } else {
            memcpy(bytes, server->address, 16);
        }
        size = (int)sizeof(*in);
    }
#ifdef __APPLE__
    ((struct sockaddr *)out)->sa_len = (uint8_t)size;
#endif
    return size;
}
