// The broker's dials on Windows (dialer_host.h).

#include "dialer_host.h"
#include "core/errno_map.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <string.h>

enum { GUEST_AF_INET6 = 10 };

static int wsa_error(void) { return -linux_errno_from_wsa(WSAGetLastError()); }

static int dial_open(void *context, unsigned family, uintptr_t *out) {
    (void)context;
    SOCKET socket = WSASocketW(family == GUEST_AF_INET6 ? AF_INET6 : AF_INET, SOCK_STREAM, IPPROTO_TCP, NULL, 0,
                               WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (socket == INVALID_SOCKET) return wsa_error();
    u_long on = 1;
    if (ioctlsocket(socket, FIONBIO, &on)) {
        int error = wsa_error();
        closesocket(socket);
        return error;
    }
    if (family == GUEST_AF_INET6) {
        DWORD off = 0; // an IPv4 proxy by its IPv4-mapped address
        setsockopt(socket, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&off, sizeof(off));
    }
    *out = (uintptr_t)socket;
    return 0;
}

static int dial_connect(void *context, uintptr_t socket, unsigned family, const KernelNetEndpoint *server) {
    (void)context;
    struct sockaddr_storage address;
    memset(&address, 0, sizeof(address));
    int size;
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
    if (!connect((SOCKET)socket, (struct sockaddr *)&address, size)) return 0;
    int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAEINPROGRESS ? -LINUX_EINPROGRESS : -linux_errno_from_wsa(error);
}

static int dial_error(void *context, uintptr_t socket) {
    (void)context;
    WSAPOLLFD ready = {.fd = (SOCKET)socket, .events = POLLWRNORM};
    if (WSAPoll(&ready, 1, 0) == 0) return -LINUX_EINPROGRESS;
    int error = 0, size = sizeof(error);
    if (getsockopt((SOCKET)socket, SOL_SOCKET, SO_ERROR, (char *)&error, &size)) error = WSAGetLastError();
    return error ? -linux_errno_from_wsa(error) : 0;
}

static int64_t dial_send(void *context, uintptr_t socket, const void *bytes, size_t size) {
    (void)context;
    int count = send((SOCKET)socket, bytes, (int)size, 0);
    return count == SOCKET_ERROR ? wsa_error() : count;
}

static int64_t dial_recv(void *context, uintptr_t socket, void *bytes, size_t size) {
    (void)context;
    int count = recv((SOCKET)socket, bytes, (int)size, 0);
    return count == SOCKET_ERROR ? wsa_error() : count;
}

static void dial_close(void *context, uintptr_t socket) {
    (void)context;
    closesocket((SOCKET)socket);
}

KernelDialerHost windows_dialer_host(void (*done)(void *context, KernelObjectId description, uint32_t serial,
                                                  uintptr_t socket, int error)) {
    return (KernelDialerHost){dial_open, dial_connect, dial_error, dial_send, dial_recv, dial_close, done};
}
