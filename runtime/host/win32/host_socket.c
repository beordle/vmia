#include "core/net/socket.h"
#include "core/errno_map.h"

#include <limits.h>
#include <winsock2.h>

int64_t host_socket_stream_queued(uintptr_t native) {
    u_long bytes;
    return ioctlsocket((SOCKET)native, (long)FIONREAD, &bytes) ? INT64_C(-1) : (int64_t)bytes;
}

int host_socket_stream_fin(uintptr_t native) {
    (void)native; // WSAPoll supplies the hangup bit.
    return 0;
}

int host_socket_set_linger(uintptr_t native, KernelSocketLinger linger) {
    const struct linger option = {.l_onoff = (u_short)linger.enabled,
        .l_linger = linger.seconds > USHRT_MAX ? USHRT_MAX : (u_short)linger.seconds};
    return setsockopt((SOCKET)native, SOL_SOCKET, SO_LINGER, (const char *)&option, sizeof(option))
        ? -linux_errno_from_wsa(WSAGetLastError()) : 0;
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
