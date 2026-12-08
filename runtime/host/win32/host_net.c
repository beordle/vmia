// The host's sockets on Windows: the backend of core/net/host_net.h over Winsock. Linux's
// numbers, layouts and errors at the boundary.
#include "core/net/host_net.h"
#include "host/win32/errno_map.h"
#include "core/event/epoll.h"
#include "core/event/waiter.h"
#include "core/fd/fd_events.h"
#include "core/fd/file_io.h"
#include "core/task/sys_signal.h"
#include "host/win32/socket_handoff.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>
#include <winsock2.h>
#include <ws2tcpip.h>

static int failure(void) { return -linux_errno_from_wsa(WSAGetLastError()); }

static INIT_ONCE startup_once = INIT_ONCE_STATIC_INIT;
static int startup_error;

static BOOL CALLBACK start_winsock(PINIT_ONCE once, void *parameter, void **context) {
    (void)once;
    (void)parameter;
    (void)context;
    WSADATA data;
    int error = WSAStartup(MAKEWORD(2, 2), &data);
    startup_error = error ? -linux_errno_from_wsa(error) : 0;
    return TRUE;
}

static int winsock(void) {
    InitOnceExecuteOnce(&startup_once, start_winsock, NULL, NULL);
    return startup_error;
}

// ---- Addresses ----------------------------------------------------------------------------------

static int to_native(const KernelSockaddr *in, uint32_t size, struct sockaddr_storage *out) {
    memset(out, 0, sizeof(*out));
    if (in->family == LINUX_AF_INET) {
        if (size < KERNEL_SOCKADDR_IN_SIZE) return -LINUX_EINVAL;
        struct sockaddr_in *address = (void *)out;
        address->sin_family = AF_INET;
        memcpy(&address->sin_port, in->in.port, 2);
        memcpy(&address->sin_addr, in->in.address, 4);
        return sizeof(*address);
    }
    if (in->family == LINUX_AF_INET6) {
        if (size < KERNEL_SOCKADDR_IN6_SIZE) return -LINUX_EINVAL;
        struct sockaddr_in6 *address = (void *)out;
        address->sin6_family = AF_INET6;
        memcpy(&address->sin6_port, in->in6.port, 2);
        address->sin6_flowinfo = in->in6.flowinfo;
        memcpy(&address->sin6_addr, in->in6.address, 16);
        address->sin6_scope_id = in->in6.scope_id;
        return sizeof(*address);
    }
    return -LINUX_EAFNOSUPPORT;
}

static uint32_t from_native(const struct sockaddr_storage *in, KernelSockaddr *out) {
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

// ---- Life -------------------------------------------------------------------------------------

static int configure(KernelHostSocket socket) {
    u_long mode = 1;
    if (ioctlsocket((SOCKET)socket, (long)FIONBIO, &mode)) return failure();
    if (!SetHandleInformation((HANDLE)socket, HANDLE_FLAG_INHERIT, 0)) return -LINUX_EIO;
    return 0;
}

static int open_socket(unsigned family, unsigned type, KernelHostSocket *out) {
    int error = winsock();
    if (error) return error;
    if (family != LINUX_AF_INET && family != LINUX_AF_INET6) return -LINUX_EAFNOSUPPORT;
    if (type != LINUX_STREAM && type != LINUX_DGRAM) return -LINUX_ESOCKTNOSUPPORT;
    SOCKET handle = socket(family == LINUX_AF_INET ? AF_INET : AF_INET6, type == LINUX_DGRAM ? SOCK_DGRAM : SOCK_STREAM,
                           type == LINUX_DGRAM ? IPPROTO_UDP : IPPROTO_TCP);
    if (handle == INVALID_SOCKET) return failure();
    if (family == LINUX_AF_INET6) {
        // Linux AF_INET6 defaults to dual-stack (IPV6_V6ONLY = 0), whereas Windows defaults to 1.
        int v6only = 0;
        (void)setsockopt(handle, IPPROTO_IPV6, IPV6_V6ONLY, (const char *)&v6only, sizeof(v6only));
    }
    if ((error = configure((KernelHostSocket)handle))) {
        closesocket(handle);
        return error;
    }
    *out = (KernelHostSocket)handle;
    return 0;
}

static int set_linger(KernelHostSocket socket, KernelSocketLinger linger) {
    const struct linger option = {.l_onoff = (u_short)linger.enabled,
        .l_linger = linger.seconds > USHRT_MAX ? USHRT_MAX : (u_short)linger.seconds};
    return setsockopt((SOCKET)socket, SOL_SOCKET, SO_LINGER, (const char *)&option, sizeof(option)) ? failure() : 0;
}

static void close_socket(KernelHostSocket native) {
    SOCKET socket = (SOCKET)native;
    if (closesocket(socket) != SOCKET_ERROR || WSAGetLastError() != WSAEWOULDBLOCK) return;
    // Winsock kept the handle open. Let the provider finish its positive linger interval.
    u_long blocking = 0;
    if (!ioctlsocket(socket, (long)FIONBIO, &blocking) && closesocket(socket) != SOCKET_ERROR) return;
    // If blocking mode is unavailable, retire the handle with the provider's background close.
    if (!set_linger(native, (KernelSocketLinger){0})) closesocket(socket);
}

void host_socket_close(uintptr_t native) { close_socket(native); }

// Windows has no socket pair: a connection over the host's loopback.
static int pair(KernelHostSocket out[2]) {
    out[0] = out[1] = KERNEL_HOST_SOCKET_NONE;
    KernelHostSocket listener;
    int error = open_socket(LINUX_AF_INET, LINUX_STREAM, &listener);
    if (error) return error;
    struct sockaddr_in address = {.sin_family = AF_INET, .sin_addr.s_addr = htonl(INADDR_LOOPBACK)};
    int length = sizeof(address);
    u_long blocking = 0;
    if (bind((SOCKET)listener, (struct sockaddr *)&address, length) || listen((SOCKET)listener, 1) ||
        getsockname((SOCKET)listener, (struct sockaddr *)&address, &length) ||
        ioctlsocket((SOCKET)listener, (long)FIONBIO, &blocking))
        error = failure();
    if (!error) error = open_socket(LINUX_AF_INET, LINUX_STREAM, &out[0]);
    if (!error && connect((SOCKET)out[0], (struct sockaddr *)&address, length) && WSAGetLastError() != WSAEWOULDBLOCK)
        error = failure();
    if (!error) {
        SOCKET accepted = accept((SOCKET)listener, NULL, NULL);
        if (accepted == INVALID_SOCKET) error = failure();
        else out[1] = (KernelHostSocket)accepted;
    }
    closesocket((SOCKET)listener);
    if (!error) error = configure(out[1]);
    for (int i = 0; i < 2 && error; ++i)
        if (out[i] != KERNEL_HOST_SOCKET_NONE) closesocket((SOCKET)out[i]);
    return error;
}

// ---- Connections --------------------------------------------------------------------------------

static int bind_socket(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    struct sockaddr_storage native;
    int length = to_native(address, size, &native);
    if (length < 0) return length;
    return bind((SOCKET)socket, (const struct sockaddr *)&native, length) ? failure() : 0;
}

static int connect_socket(KernelHostSocket socket, const KernelSockaddr *address, uint32_t size) {
    struct sockaddr_storage native;
    int length = to_native(address, size, &native);
    if (length < 0) return length;
    return connect((SOCKET)socket, (const struct sockaddr *)&native, length) ? failure() : 0;
}

static int disconnect(KernelHostSocket socket) {
    struct sockaddr unspecified = {.sa_family = AF_UNSPEC};
    return connect((SOCKET)socket, &unspecified, sizeof(unspecified)) ? failure() : 0;
}

static int listen_socket(KernelHostSocket socket, int backlog) {
    return listen((SOCKET)socket, backlog) ? failure() : 0;
}

static int accept_socket(KernelHostSocket socket, KernelSockaddr *peer, uint32_t *size, KernelHostSocket *out) {
    struct sockaddr_storage native;
    int length = sizeof(native);
    SOCKET handle = accept((SOCKET)socket, (struct sockaddr *)&native, &length);
    if (handle == INVALID_SOCKET) return failure();
    if (peer) *size = from_native(&native, peer);
    *out = (KernelHostSocket)handle;
    return 0;
}

static int name(KernelHostSocket socket, int peer, unsigned family, KernelSockaddr *out, uint32_t *size) {
    struct sockaddr_storage native;
    int length = sizeof(native);
    if (!(peer ? getpeername((SOCKET)socket, (struct sockaddr *)&native, &length)
               : getsockname((SOCKET)socket, (struct sockaddr *)&native, &length))) {
        *size = from_native(&native, out);
        return 0;
    }
    int error = WSAGetLastError();
    // Winsock reports WSAEINVAL before a UDP socket has acquired a local name: Linux's is the
    // wildcard and port 0.
    if (peer || error != WSAEINVAL || (family != LINUX_AF_INET && family != LINUX_AF_INET6))
        return -linux_errno_from_wsa(error);
    memset(out, 0, sizeof(*out));
    out->family = (uint16_t)family;
    *size = family == LINUX_AF_INET ? KERNEL_SOCKADDR_IN_SIZE : KERNEL_SOCKADDR_IN6_SIZE;
    return 0;
}

static int shutdown_socket(KernelHostSocket socket, int how) {
    return shutdown((SOCKET)socket, how == 0 ? SD_RECEIVE : how == 1 ? SD_SEND : SD_BOTH) ? failure() : 0;
}

// ---- Data ---------------------------------------------------------------------------------------

static int native_flags(unsigned flags) {
    return (flags & LINUX_MSG_PEEK ? MSG_PEEK : 0) | (flags & LINUX_MSG_OOB ? MSG_OOB : 0);
}

static int64_t send_data(KernelHostSocket socket, const void *data, size_t size, unsigned flags,
                         const KernelSockaddr *to, uint32_t to_size) {
    struct sockaddr_storage native;
    int length = 0;
    if (to) {
        length = to_native(to, to_size, &native);
        if (length < 0) return length;
    }
    int count = size > INT_MAX ? INT_MAX : (int)size;
    int result = to ? sendto((SOCKET)socket, data, count, native_flags(flags), (const struct sockaddr *)&native, length)
                    : send((SOCKET)socket, data, count, native_flags(flags));
    return result == SOCKET_ERROR ? failure() : result;
}

static int64_t receive_data(KernelHostSocket socket, void *data, size_t size, unsigned flags, KernelSockaddr *from,
                            uint32_t *from_size, KernelTimespec *timestamp) {
    (void)timestamp;
    struct sockaddr_storage native;
    int length = sizeof(native);
    int count = size > INT_MAX ? INT_MAX : (int)size;
    int result = from ? recvfrom((SOCKET)socket, data, count, native_flags(flags), (struct sockaddr *)&native, &length)
                      : recv((SOCKET)socket, data, count, native_flags(flags));
    if (result == SOCKET_ERROR) {
        int error = WSAGetLastError();
        // Winsock's nonblocking socket has no urgent byte to give (WSAEWOULDBLOCK) where Linux
        // has none either: EINVAL ("Yes this is right!", tcp_recv_urg).
        if ((flags & LINUX_MSG_OOB) && error == WSAEWOULDBLOCK) return -LINUX_EINVAL;
        return -linux_errno_from_wsa(error);
    }
    if (from) *from_size = from_native(&native, from);
    return result;
}

// ---- Options ------------------------------------------------------------------------------------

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
        case LINUX_SO_ACCEPTCONN: return SO_ACCEPTCONN;
        default: return -1; // no SO_REUSEPORT: core keeps it
        }
    case LINUX_TCP:
        *native_level = IPPROTO_TCP;
        if (name == LINUX_TCP_NODELAY) return TCP_NODELAY;
#ifdef TCP_MAXSEG
        if (name == LINUX_TCP_MAXSEG) return TCP_MAXSEG;
#endif
        return -1; // no TCP_CORK
    case LINUX_IPV6:
        *native_level = IPPROTO_IPV6;
        return name == LINUX_IPV6_V6ONLY ? IPV6_V6ONLY : -1;
    default: return -1;
    }
}

static int get_option(KernelHostSocket socket, int level, int name, int *value) {
    int native_level, option = native_option(level, name, &native_level);
    if (option < 0) return -LINUX_ENOPROTOOPT;
    int size = sizeof(*value);
    *value = 0;
    if (getsockopt((SOCKET)socket, native_level, option, (char *)value, &size)) return failure();
    if (level == LINUX_SOL_SOCKET && name == LINUX_SO_TYPE)
        *value = *value == SOCK_DGRAM ? LINUX_DGRAM : *value == SOCK_STREAM ? LINUX_STREAM : *value;
    return 0;
}

static int set_option(KernelHostSocket socket, int level, int name, int value) {
    int native_level, option = native_option(level, name, &native_level);
    if (option < 0) return -LINUX_ENOPROTOOPT;
    return setsockopt((SOCKET)socket, native_level, option, (const char *)&value, sizeof(value)) ? failure() : 0;
}

static void host_interface(const KernelSockApply *apply, struct in_addr *out) {
    static const uint8_t loopback[4] = {127, 0, 0, 1};
    memset(out, 0, sizeof(*out));
    if (apply->ifindex == 1 || apply->local[0] == 127) memcpy(out, loopback, 4);
}

static int apply_option(KernelHostSocket socket, const KernelSockApply *apply) {
    int level = SOL_SOCKET, option = -1, value = apply->value;
    const void *data = &value;
    int size = sizeof(value);
    struct linger linger;
    struct in_addr address;
    struct ip_mreq request;
    switch (apply->what) {
    case KERNEL_SOCKOPT_APPLY_NONE: return 0;
    case KERNEL_SOCKOPT_APPLY_KEEPALIVE: option = SO_KEEPALIVE; break;
    case KERNEL_SOCKOPT_APPLY_OOBINLINE: option = SO_OOBINLINE; break;
    case KERNEL_SOCKOPT_APPLY_DONTROUTE: option = SO_DONTROUTE; break;
    case KERNEL_SOCKOPT_APPLY_LINGER:
        linger = (struct linger){.l_onoff = (u_short)apply->value,
                                 .l_linger = (u_short)(apply->value2 > 0xffff ? 0xffff : apply->value2)};
        option = SO_LINGER;
        data = &linger;
        size = sizeof(linger);
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPIDLE:
#ifdef TCP_KEEPIDLE
        level = IPPROTO_TCP, option = TCP_KEEPIDLE;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPINTVL:
#ifdef TCP_KEEPINTVL
        level = IPPROTO_TCP, option = TCP_KEEPINTVL;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_TCP_KEEPCNT:
#ifdef TCP_KEEPCNT
        level = IPPROTO_TCP, option = TCP_KEEPCNT;
#endif
        break;
    case KERNEL_SOCKOPT_APPLY_IP_TOS: level = IPPROTO_IP, option = IP_TOS; break;
    case KERNEL_SOCKOPT_APPLY_IP_TTL: level = IPPROTO_IP, option = IP_TTL; break;
    case KERNEL_SOCKOPT_APPLY_IP_MULTICAST_TTL: case KERNEL_SOCKOPT_APPLY_IP_MULTICAST_LOOP:
        level = IPPROTO_IP;
        option = apply->what == KERNEL_SOCKOPT_APPLY_IP_MULTICAST_TTL ? IP_MULTICAST_TTL : IP_MULTICAST_LOOP;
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
#ifdef IPV6_TCLASS
    case KERNEL_SOCKOPT_APPLY_IPV6_TCLASS: level = IPPROTO_IPV6, option = IPV6_TCLASS; break;
#endif
    default: break; // RCVLOWAT, PRIORITY, the TCP options Winsock does not have
    }
    if (option < 0) return 0;
    return setsockopt((SOCKET)socket, level, option, (const char *)data, size) ? failure() : 0;
}

static int take_error(KernelHostSocket socket) {
    int value = 0, size = sizeof(value);
    if (getsockopt((SOCKET)socket, SOL_SOCKET, SO_ERROR, (char *)&value, &size)) return failure();
    return linux_errno_from_wsa(value);
}

static int peer_owner(KernelHostSocket socket, int *same_user, int *same_group) {
    (void)socket;
    (void)same_user;
    (void)same_group;
    return -LINUX_EOPNOTSUPP;
}

static int describe(KernelHostSocket socket, unsigned *family, unsigned *type, KernelSocketLinger *linger) {
    (void)socket;
    (void)family;
    (void)type;
    (void)linger;
    return -LINUX_EOPNOTSUPP;
}

// ---- Readiness ----------------------------------------------------------------------------------

static short poll_events(uint32_t events) {
    return (short)((events & (GUEST_EVENT_IN | GUEST_EVENT_RDNORM | GUEST_EVENT_RDHUP) ? POLLIN : 0) |
                   (events & (GUEST_EVENT_OUT | GUEST_EVENT_WRNORM) ? POLLOUT : 0));
}

static uint32_t poll_result(short revents) {
    uint32_t ready = 0;
    if (revents & (POLLIN | POLLRDNORM)) ready |= GUEST_EVENT_IN;
    if (revents & (POLLOUT | POLLWRNORM)) ready |= GUEST_EVENT_OUT;
    if (revents & POLLERR) ready |= GUEST_EVENT_ERR;
    if (revents & POLLHUP) ready |= GUEST_EVENT_HUP;
    if (revents & POLLNVAL) ready |= KERNEL_NET_POLL_NVAL;
    return ready;
}

static int64_t poll_socket(KernelHostSocket socket, uint32_t events) {
    WSAPOLLFD query = {.fd = (SOCKET)socket, .events = poll_events(events)};
    if (WSAPoll(&query, 1, 0) == SOCKET_ERROR) return failure();
    return poll_result(query.revents);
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
    if (winsock() || !InitOnceExecuteOnce(&wake_once, create_wake_slot, NULL, NULL)) return NULL;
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

// KernelHostNet.wait: WSAPoll with the thread's own wake socket, which the blocker's wake callback
// sends to.
static void wait_sockets(KernelHostWait *waits, size_t count, KernelThreadBlocker *blocker, int64_t deadline) {
    SocketWake *wake = thread_socket_wake();
    WSAPOLLFD local[9];
    WSAPOLLFD *descriptors = count < 9 ? local : malloc((count + 1) * sizeof(*descriptors));
    if (!wake || !descriptors) {
        if (descriptors && descriptors != local) free(descriptors);
        int64_t retry = kernel_clock_monotonic_ns() + INT64_C(5000000);
        kernel_blocker_wait_interruptible(blocker, deadline < 0 || retry < deadline ? retry : deadline);
        return;
    }
    char byte;
    while (recv(wake->socket, &byte, 1, 0) > 0) {}
    descriptors[0] = (WSAPOLLFD){.fd = wake->socket, .events = POLLIN};
    for (size_t i = 0; i < count; ++i)
        descriptors[i + 1] = (WSAPOLLFD){.fd = (SOCKET)waits[i].resource.handle, .events = poll_events(waits[i].events)};
    kernel_mutex_lock(&blocker->lock);
    blocker->wake_cb = socket_wake;
    blocker->wake_ctx = wake;
    int signaled = blocker->signaled;
    kernel_mutex_unlock(&blocker->lock);
    kernel_blocker_enter_interruptible(blocker);
    if (!signaled && !(kernel_current && kernel_signal_deliverable(kernel_current))) {
        int64_t left = deadline < 0 ? -1 : deadline - kernel_clock_monotonic_ns();
        int64_t ms = deadline < 0 ? -1 : left <= 0 ? 0 : left / 1000000 + (left % 1000000 != 0);
        WSAPoll(descriptors, (ULONG)count + 1, ms > INT_MAX ? INT_MAX : (int)ms);
    }
    kernel_blocker_leave_interruptible();
    kernel_mutex_lock(&blocker->lock);
    blocker->wake_cb = NULL;
    blocker->wake_ctx = NULL;
    kernel_mutex_unlock(&blocker->lock);
    if (descriptors != local) free(descriptors);
}

// ---- Queues and the host's own ways ---------------------------------------------------------------

static int64_t stream_queued(KernelHostSocket socket) {
    u_long bytes;
    return ioctlsocket((SOCKET)socket, (long)FIONREAD, &bytes) ? failure() : (int64_t)bytes;
}

static int64_t datagram_queued(KernelHostSocket socket) {
    // Winsock FIONREAD can include multiple messages. A zero count needs no peek.
    u_long bytes;
    if (ioctlsocket((SOCKET)socket, (long)FIONREAD, &bytes)) return failure();
    if (!bytes) return 0;
    char *buffer = malloc(GUEST_STREAM_CHUNK);
    if (!buffer) return -LINUX_ENOMEM;
    int64_t size = receive_data(socket, buffer, GUEST_STREAM_CHUNK, LINUX_MSG_PEEK, NULL, NULL, NULL);
    free(buffer);
    return size;
}

static int stream_fin(KernelHostSocket socket) {
    (void)socket; // WSAPoll supplies the hangup bit.
    return 0;
}

static int stream_received_fin(KernelHostSocket socket) {
    WSAPOLLFD probe = {.fd = (SOCKET)socket, .events = POLLIN};
    return WSAPoll(&probe, 1, 0) > 0 && (probe.revents & (POLLHUP | POLLERR)) == POLLHUP;
}

static int stream_end(KernelHostSocket socket) {
    char byte;
    int count = recv((SOCKET)socket, &byte, 1, MSG_PEEK);
    if (count == 0) return 1;
    if (count == SOCKET_ERROR && WSAGetLastError() == WSAECONNRESET) return -LINUX_ECONNRESET;
    return 0;
}

static int receive_capacity(KernelHostSocket socket) {
    int bytes = 0, length = sizeof(bytes);
    if (getsockopt((SOCKET)socket, SOL_SOCKET, SO_RCVBUF, (char *)&bytes, &length)) return 0;
    return bytes > 0 ? bytes : 0;
}

static int set_udp_receive_buffer(KernelHostSocket socket, int requested, int *budget) {
    // Winsock requests a payload size, unlike Linux's accounting value returned to the guest.
    int minimum = *budget / 2;
    int bytes = requested >= 0 && requested < minimum ? minimum : requested;
    return setsockopt((SOCKET)socket, SOL_SOCKET, SO_RCVBUF, (const char *)&bytes, sizeof(bytes)) ? failure() : 0;
}

static int set_receive_timestamp(KernelHostSocket socket, int enabled, int datagram) {
    (void)socket;
    (void)enabled;
    (void)datagram;
    return -LINUX_ENOPROTOOPT;
}

const KernelHostNet kernel_host_net = {
    .quirks = KERNEL_NET_RESET_TAKEN | KERNEL_NET_RESET_NOT_IN_ERROR | KERNEL_NET_ERROR_STICKY,
    .open = open_socket,
    .configure = configure,
    .close = close_socket,
    .pair = pair,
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
    .peer_owner = peer_owner,
    .describe = describe,
    .poll = poll_socket,
    .wait = wait_sockets,
    .stream_queued = stream_queued,
    .datagram_queued = datagram_queued,
    .stream_fin = stream_fin,
    .stream_received_fin = stream_received_fin,
    .stream_end = stream_end,
    .receive_capacity = receive_capacity,
    .set_linger = set_linger,
    .set_udp_receive_buffer = set_udp_receive_buffer,
    .set_receive_timestamp = set_receive_timestamp,
};
