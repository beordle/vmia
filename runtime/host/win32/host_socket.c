#include "core/net/socket.h"
#include "core/errno_map.h"

#include <limits.h>
#include <winsock2.h>

int64_t host_socket_stream_queued(uintptr_t native) {
    u_long bytes;
    return ioctlsocket((SOCKET)native, (long)FIONREAD, &bytes)
        ? -linux_errno_from_wsa(WSAGetLastError()) : (int64_t)bytes;
}

int host_socket_stream_fin(uintptr_t native) {
    (void)native; // WSAPoll supplies the hangup bit.
    return 0;
}

int host_socket_stream_received_fin(uintptr_t native) {
    WSAPOLLFD probe = {.fd = (SOCKET)native, .events = POLLIN};
    return WSAPoll(&probe, 1, 0) > 0 && (probe.revents & (POLLHUP | POLLERR)) == POLLHUP;
}

int host_socket_stream_end(uintptr_t native) {
    char byte;
    int count = recv((SOCKET)native, &byte, 1, MSG_PEEK);
    if (count == 0) return 1;
    if (count == SOCKET_ERROR && WSAGetLastError() == WSAECONNRESET) return -LINUX_ECONNRESET;
    return 0;
}

int host_socket_set_linger(uintptr_t native, KernelSocketLinger linger) {
    const struct linger option = {.l_onoff = (u_short)linger.enabled,
        .l_linger = linger.seconds > USHRT_MAX ? USHRT_MAX : (u_short)linger.seconds};
    return setsockopt((SOCKET)native, SOL_SOCKET, SO_LINGER, (const char *)&option, sizeof(option))
        ? -linux_errno_from_wsa(WSAGetLastError()) : 0;
}

int host_socket_set_receive_timestamp(uintptr_t native, int enabled, int datagram) {
    (void)native;
    (void)enabled;
    (void)datagram;
    return -LINUX_ENOPROTOOPT;
}

int64_t host_socket_receive(uintptr_t native, void *buffer, size_t size, int flags,
                            void *peer, uint32_t *peer_size, KernelTimespec *timestamp) {
    (void)timestamp;
    int length = peer_size ? (int)*peer_size : 0;
    int result = peer ? recvfrom((SOCKET)native, buffer, (int)size, flags, peer, &length)
                      : recv((SOCKET)native, buffer, (int)size, flags);
    if (result == SOCKET_ERROR) return -linux_errno_from_wsa(WSAGetLastError());
    if (peer_size) *peer_size = (uint32_t)length;
    return result;
}

void host_socket_close(uintptr_t native) {
    SOCKET socket = (SOCKET)native;
    if (closesocket(socket) != SOCKET_ERROR || WSAGetLastError() != WSAEWOULDBLOCK) return;
    // Winsock kept the handle open. Let the provider finish its positive linger interval.
    u_long blocking = 0;
    if (!ioctlsocket(socket, (long)FIONBIO, &blocking) && closesocket(socket) != SOCKET_ERROR) return;
    // If blocking mode is unavailable, retire the handle with the provider's background close.
    if (!host_socket_set_linger(native, (KernelSocketLinger){0})) closesocket(socket);
}
