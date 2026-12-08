#include "host/win32/socket_handoff.h"
#include "host/win32/errno_map.h"
#include "core/net/socket.h"

#include <winsock2.h>
#include <windows.h>
#include <string.h>

static int duplicate_sockets(void *out, const void *context, size_t size, uint32_t pid) {
    WSAPROTOCOL_INFOW *packets = out;
    const uintptr_t *sockets = context;
    for (size_t index = 0; index < size / sizeof(*packets); ++index) {
        if (WSADuplicateSocketW((SOCKET)sockets[index], pid, &packets[index]))
            return -linux_errno_from_wsa(WSAGetLastError());
    }
    return 0;
}

int windows_socket_handoff_add(WindowsSnapshot *snapshot, uint32_t tag, const uintptr_t *sockets, size_t count) {
    if (!count) return 0;
    return windows_snapshot_add_prepared(snapshot, tag, sockets, count * sizeof(WSAPROTOCOL_INFOW), duplicate_sockets);
}

static BOOL CALLBACK start_winsock(INIT_ONCE *once, void *parameter, void **context) {
    (void)once, (void)context;
    WSADATA data;
    int *error = parameter;
    *error = WSAStartup(MAKEWORD(2, 2), &data);
    return !*error;
}

int windows_socket_handoff_open(const void *packets, size_t size, uint32_t index, uintptr_t *out) {
    if (!packets || size % sizeof(WSAPROTOCOL_INFOW) || index >= size / sizeof(WSAPROTOCOL_INFOW))
        return -LINUX_EINVAL;
    // With an inherited listener this can be the new worker's first Winsock operation.
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    int error = 0;
    if (!InitOnceExecuteOnce(&once, start_winsock, &error, NULL)) return error ? -linux_errno_from_wsa(error) : -LINUX_EIO;
    WSAPROTOCOL_INFOW packet;
    memcpy(&packet, (const unsigned char *)packets + index * sizeof(packet), sizeof(packet));
    SOCKET socket = WSASocketW(FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, FROM_PROTOCOL_INFO, &packet, 0,
                               WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
    if (socket == INVALID_SOCKET) return -linux_errno_from_wsa(WSAGetLastError());
    u_long nonblocking = 1;
    if (ioctlsocket(socket, (long)FIONBIO, &nonblocking)) {
        error = WSAGetLastError();
        host_socket_close((uintptr_t)socket);
        return -linux_errno_from_wsa(error);
    }
    *out = (uintptr_t)socket;
    return 0;
}
