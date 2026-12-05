#include "core/net/socket.h"
#include "core/errno_map.h"
#include "core/event/waiter.h"
#include "core/fd/fd_events.h"
#include "core/fd/file_io.h"
#include "core/task/sys_signal.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>

int64_t host_socket_stream_queued(uintptr_t native) {
    u_long bytes;
    return ioctlsocket((SOCKET)native, (long)FIONREAD, &bytes)
        ? -linux_errno_from_wsa(WSAGetLastError()) : (int64_t)bytes;
}

int64_t host_socket_datagram_queued(uintptr_t native) {
    // Winsock FIONREAD can include multiple messages. A zero count needs no peek.
    u_long bytes;
    if (ioctlsocket((SOCKET)native, (long)FIONREAD, &bytes)) return -linux_errno_from_wsa(WSAGetLastError());
    if (!bytes) return 0;
    char *buffer = malloc(GUEST_STREAM_CHUNK);
    if (!buffer) return -LINUX_ENOMEM;
    int64_t size = host_socket_receive(native, buffer, GUEST_STREAM_CHUNK, MSG_PEEK, NULL, NULL, NULL);
    free(buffer);
    return size;
}

int host_socket_udp_local(uintptr_t native, int family, void *address, uint32_t capacity) {
    int length = (int)capacity;
    if (!getsockname((SOCKET)native, address, &length)) return length;
    int error = WSAGetLastError();
    // Winsock reports WSAEINVAL before a UDP socket has acquired a local name.
    if (error != WSAEINVAL) return -linux_errno_from_wsa(error);
    length = family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
    if ((uint32_t)length > capacity) return -LINUX_EINVAL;
    memset(address, 0, (size_t)length);
    ((struct sockaddr *)address)->sa_family = (ADDRESS_FAMILY)family;
    return length;
}

typedef struct {
    SOCKET socket;
    struct sockaddr_in address;
} SocketWake;

static INIT_ONCE wake_once = INIT_ONCE_STATIC_INIT;
static DWORD wake_slot;

static VOID CALLBACK release_socket_wake(void *context) {
    SocketWake *wake = context;
    closesocket(wake->socket);
    free(wake);
}

static BOOL CALLBACK create_wake_slot(PINIT_ONCE once, void *parameter, void **context) {
    (void)once;
    (void)parameter;
    (void)context;
    wake_slot = FlsAlloc(release_socket_wake);
    return wake_slot != FLS_OUT_OF_INDEXES;
}

// Each waiting thread owns its endpoint. It outlives its blocker callbacks and no
// other thread waiting in WSAPoll can drain it.
static SocketWake *thread_socket_wake(void) {
    if (!InitOnceExecuteOnce(&wake_once, create_wake_slot, NULL, NULL)) return NULL;
    SocketWake *wake = FlsGetValue(wake_slot);
    if (wake) return wake;
    wake = malloc(sizeof(*wake));
    if (!wake) return NULL;
    *wake = (SocketWake){.socket = socket(AF_INET, SOCK_DGRAM, 0),
                         .address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)}};
    int address_size = sizeof(wake->address);
    u_long nonblock = 1;
    if (wake->socket == INVALID_SOCKET || ioctlsocket(wake->socket, (long)FIONBIO, &nonblock) ||
        !SetHandleInformation((HANDLE)wake->socket, HANDLE_FLAG_INHERIT, 0) ||
        bind(wake->socket, (const struct sockaddr *)&wake->address, address_size) ||
        getsockname(wake->socket, (struct sockaddr *)&wake->address, &address_size) ||
        !FlsSetValue(wake_slot, wake)) {
        if (wake->socket != INVALID_SOCKET) closesocket(wake->socket);
        free(wake);
        return NULL;
    }
    return wake;
}

static void socket_wake(void *context, uint32_t events) {
    (void)events;
    const SocketWake *wake = context;
    (void)sendto(wake->socket, "\0", 1, 0, (const struct sockaddr *)&wake->address, sizeof(wake->address));
}

void host_socket_wait(GuestFdResource resource, uint32_t events, KernelThreadBlocker *blocker, int64_t deadline) {
    SocketWake *wake = thread_socket_wake();
    if (!wake) {
        int64_t retry = kernel_clock_monotonic_ns() + INT64_C(5000000);
        kernel_blocker_wait_interruptible(blocker, deadline < 0 || retry < deadline ? retry : deadline);
        return;
    }
    char byte;
    while (recv(wake->socket, &byte, 1, 0) > 0) {}
    WSAPOLLFD descriptors[] = {{.fd = wake->socket, .events = POLLIN},
                              {.fd = (SOCKET)guest_socket_handle(resource),
                               .events = events & GUEST_EVENT_OUT ? POLLOUT : POLLIN}};
    kernel_mutex_lock(&blocker->lock);
    blocker->wake_cb = socket_wake;
    blocker->wake_ctx = wake;
    int signaled = blocker->signaled;
    kernel_mutex_unlock(&blocker->lock);
    kernel_blocker_enter_interruptible(blocker);
    if (!signaled && !(kernel_current && kernel_signal_deliverable(kernel_current))) {
        int64_t left = deadline < 0 ? -1 : deadline - kernel_clock_monotonic_ns();
        int64_t ms = deadline < 0 ? -1 : left <= 0 ? 0 : left / 1000000 + (left % 1000000 != 0);
        WSAPoll(descriptors, 2, ms > INT_MAX ? INT_MAX : (int)ms);
    }
    kernel_blocker_leave_interruptible();
    kernel_mutex_lock(&blocker->lock);
    blocker->wake_cb = NULL;
    blocker->wake_ctx = NULL;
    kernel_mutex_unlock(&blocker->lock);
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

int host_socket_set_udp_receive_buffer(uintptr_t native, int requested, int *budget) {
    // Winsock requests a payload size, unlike Linux's accounting value returned to the guest.
    int minimum = *budget / 2;
    int bytes = requested >= 0 && requested < minimum ? minimum : requested;
    return setsockopt((SOCKET)native, SOL_SOCKET, SO_RCVBUF, (const char *)&bytes, sizeof(bytes))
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

int64_t host_socket_send_packet(uintptr_t native, const void *buffer, size_t size, int flags,
                                const void *peer, uint32_t peer_size) {
    int result = sendto((SOCKET)native, buffer, (int)size, flags, peer, (int)peer_size);
    return result == SOCKET_ERROR ? -linux_errno_from_wsa(WSAGetLastError()) : result;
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
