// The broker's dials on Windows (dialer_host.h).

#include "dialer_host.h"
#include "host/win32/errno_map.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <string.h>
#include "host/common/socket_addr.h"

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
    int size = host_net_endpoint_to_native(family, server, &address);
    if (size < 0) return size;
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

KernelDialerHost windows_dialer_host(void (*done)(void *context, const KernelDialEnd *end)) {
    return (KernelDialerHost){dial_open, dial_connect, dial_error, dial_send, dial_recv, dial_close, done};
}
