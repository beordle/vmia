#include "core/net/socket.h"
#include "core/errno_map.h"
#include "core/fd/fd_events.h"
#include "poll_wait.h"
#include "control_message.h"

#include <errno.h>
#include <limits.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
#ifdef __linux__
#include <netinet/in.h>
#include <netinet/tcp.h>
#endif
#ifdef __APPLE__
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/event.h>
#include <sys/sysctl.h>
#include <sys/time.h>
#if defined(TCP_CONNECTION_INFO) && __has_include(<netinet/tcp_fsm.h>)
#include <netinet/tcp_fsm.h>
#define HAVE_TCP_CONNECTION_STATE
#endif
#endif

int64_t host_socket_stream_queued(uintptr_t native) {
    int bytes;
    return ioctl((int)native, FIONREAD, &bytes) ? -linux_errno_from_posix(errno) : bytes;
}

int64_t host_socket_datagram_queued(uintptr_t native) {
#ifdef __APPLE__
    int bytes;
    socklen_t size = sizeof(bytes);
    return getsockopt((int)native, SOL_SOCKET, SO_NREAD, &bytes, &size)
        ? -linux_errno_from_posix(errno) : bytes;
#else
    int bytes;
    return ioctl((int)native, FIONREAD, &bytes) ? -linux_errno_from_posix(errno) : bytes;
#endif
}

int host_socket_udp_local(uintptr_t native, int family, void *address, uint32_t capacity) {
    (void)family;
    socklen_t length = capacity;
    return getsockname((int)native, address, &length) ? -linux_errno_from_posix(errno) : (int)length;
}

void host_socket_wait(GuestFdResource resource, uint32_t events, KernelThreadBlocker *blocker, int64_t deadline) {
    struct pollfd descriptors[2] = {{0}, {.fd = (int)guest_socket_handle(resource),
                                         .events = events & GUEST_EVENT_OUT ? POLLOUT : POLLIN}};
    host_posix_poll_wait(descriptors, 2, blocker, deadline);
}

static int stream_connection_state(uintptr_t native) {
#ifdef HAVE_TCP_CONNECTION_STATE
    struct tcp_connection_info info;
    socklen_t length = sizeof(info);
    if (!getsockopt((int)native, IPPROTO_TCP, TCP_CONNECTION_INFO, &info, &length))
        return info.tcpi_state;
#else
    (void)native;
#endif
    return -1;
}

static int stream_state_saw_fin(int state) {
#ifdef HAVE_TCP_CONNECTION_STATE
    return state == TCPS_CLOSE_WAIT || state == TCPS_CLOSING ||
           state == TCPS_LAST_ACK || state == TCPS_TIME_WAIT;
#else
    (void)state;
    return 0;
#endif
}

int host_socket_stream_fin(uintptr_t native) {
    int state = stream_connection_state(native);
#ifdef HAVE_TCP_CONNECTION_STATE
    if (state == TCPS_CLOSED) return 1;
#endif
    return stream_state_saw_fin(state);
}

int host_socket_stream_received_fin(uintptr_t native) {
#ifdef __linux__
    struct tcp_info info;
    socklen_t length = sizeof(info);
    if (getsockopt((int)native, IPPROTO_TCP, TCP_INFO, &info, &length)) return 0;
    return info.tcpi_state == TCP_CLOSE_WAIT || info.tcpi_state == TCP_CLOSING ||
           info.tcpi_state == TCP_LAST_ACK || info.tcpi_state == TCP_TIME_WAIT;
#else
    return stream_state_saw_fin(stream_connection_state(native));
#endif
}

#ifdef __APPLE__
int host_socket_udp_has_input(uintptr_t native) {
    int bytes;
    socklen_t length = sizeof(bytes);
    if (!getsockopt((int)native, SOL_SOCKET, SO_NREAD, &bytes, &length) && bytes > 0) return 1;
    int packets;
    length = sizeof(packets);
    // A datagram with no payload is still one packet.
    return getsockopt((int)native, SOL_SOCKET, SO_NUMRCVPKT, &packets, &length) || packets > 0;
}

int host_socket_udp_poll(uintptr_t native, uint32_t *ready, int take_error) {
    int error = 0;
    socklen_t length = sizeof(error);
    if (take_error && getsockopt((int)native, SOL_SOCKET, SO_ERROR, &error, &length)) error = 0;
    if (!host_socket_udp_has_input(native)) *ready &= ~(GUEST_EVENT_IN | GUEST_EVENT_RDNORM);
    return linux_errno_from_posix(error);
}

int host_socket_stream_close_wait(uintptr_t native) {
#ifdef HAVE_TCP_CONNECTION_STATE
    return stream_connection_state(native) == TCPS_CLOSE_WAIT;
#else
    (void)native;
    return 0;
#endif
}

int host_socket_stream_end(uintptr_t native) {
    char byte;
    ssize_t count = recv((int)native, &byte, 1, MSG_PEEK);
    if (!count) return 1;
    if (count < 0) return errno == ECONNRESET ? -LINUX_ECONNRESET : 0;
    return stream_state_saw_fin(stream_connection_state(native));
}

int host_socket_stream_hangup_error(uintptr_t native) {
    char byte;
    ssize_t count = recv((int)native, &byte, 1, MSG_PEEK);
    if (count <= 0) return count < 0 && errno == ECONNRESET ? LINUX_ECONNRESET : 0;

    // A peek returns queued data before an error. EV_EOF carries the pending socket
    // errno even while the receive queue is still readable.
    int queue = kqueue();
    if (queue < 0) return 0;
    struct kevent change, event;
    const struct timespec now = {0};
    EV_SET(&change, native, EVFILT_READ, EV_ADD, 0, 0, NULL);
    int ready = kevent(queue, &change, 1, &event, 1, &now);
    close(queue);
    return ready == 1 && (event.flags & EV_EOF) && !(event.flags & EV_ERROR)
        ? linux_errno_from_posix((int)event.fflags) : 0;
}
#endif

int host_socket_set_linger(uintptr_t native, KernelSocketLinger linger) {
    int name = SO_LINGER;
#if defined(__APPLE__) && defined(SO_LINGER_SEC)
    // Darwin stores linger in signed short kernel ticks. Saturate before conversion.
    struct clockinfo clock = {0};
    size_t size = sizeof(clock);
    if (sysctlbyname("kern.clockrate", &clock, &size, NULL, 0) || clock.hz <= 0)
        clock.hz = (int)sysconf(_SC_CLK_TCK);
    if (clock.hz <= 0) return -LINUX_EIO;
    int maximum = SHRT_MAX / clock.hz;
    if (linger.seconds > maximum) linger.seconds = maximum;
    name = SO_LINGER_SEC;
#endif
    const struct linger option = {.l_onoff = linger.enabled, .l_linger = linger.seconds};
    return setsockopt((int)native, SOL_SOCKET, name, &option, sizeof(option))
        ? -linux_errno_from_posix(errno) : 0;
}

int host_socket_set_udp_receive_buffer(uintptr_t native, int requested, int *budget) {
    int bytes = requested;
#ifdef __APPLE__
    if (requested >= 0) {
        // XNU charges the source address and ancillary data against the high-water mark.
        // Leave room for the address and arrival timestamp in addition to the guest budget.
        const int metadata = sizeof(struct sockaddr_storage) + CMSG_SPACE(sizeof(struct timeval));
        bytes = *budget < INT_MAX - metadata ? *budget + metadata : INT_MAX;
    }
#endif
    int result = setsockopt((int)native, SOL_SOCKET, SO_RCVBUF, &bytes, sizeof(bytes));
#ifdef __APPLE__
    // A large request can fit the host limit before adding Linux's accounting allowance.
    if (result && errno == ENOBUFS && requested > 0 && bytes != requested)
        result = setsockopt((int)native, SOL_SOCKET, SO_RCVBUF, &requested, sizeof(requested));
#endif
    if (result) return -linux_errno_from_posix(errno);
#ifdef __linux__
    socklen_t size = sizeof(bytes);
    if (!getsockopt((int)native, SOL_SOCKET, SO_RCVBUF, &bytes, &size) && bytes > 0) *budget = bytes;
#endif
    return 0;
}

int host_socket_set_receive_timestamp(uintptr_t native, int enabled, int datagram) {
#ifdef __linux__
    (void)datagram;
    return setsockopt((int)native, SOL_SOCKET, SO_TIMESTAMPNS, &enabled, sizeof(enabled))
        ? -linux_errno_from_posix(errno) : 0;
#elif defined(__APPLE__)
    if (!datagram) return -LINUX_ENOPROTOOPT;
    return setsockopt((int)native, SOL_SOCKET, SO_TIMESTAMP, &enabled, sizeof(enabled))
        ? -linux_errno_from_posix(errno) : 0;
#else
    (void)native;
    (void)enabled;
    (void)datagram;
    return -LINUX_ENOPROTOOPT;
#endif
}

int64_t host_socket_receive(uintptr_t native, void *buffer, size_t size, int flags,
                            void *peer, uint32_t *peer_size, KernelTimespec *timestamp) {
    socklen_t length = peer_size ? (socklen_t)*peer_size : 0;
#if defined(__linux__) || defined(__APPLE__)
    if (timestamp) {
#ifdef __APPLE__
        typedef struct timeval NativeTimestamp;
        const int type = SCM_TIMESTAMP;
#else
        typedef struct timespec NativeTimestamp;
        const int type = SCM_TIMESTAMPNS;
#endif
        union { struct cmsghdr align; unsigned char bytes[CMSG_SPACE(sizeof(NativeTimestamp))]; } control;
        struct iovec vector = {.iov_base = buffer, .iov_len = size};
        struct msghdr message = {.msg_name = peer, .msg_namelen = length, .msg_iov = &vector, .msg_iovlen = 1,
                                 .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
        ssize_t result = recvmsg((int)native, &message, flags);
        if (result < 0) return -linux_errno_from_posix(errno);
        if (peer_size) *peer_size = message.msg_namelen;
        for (struct cmsghdr *header = posix_control_first(&message); header;
                header = posix_control_next(&message, header)) {
            NativeTimestamp time;
            if (header->cmsg_level == SOL_SOCKET && header->cmsg_type == type &&
                header->cmsg_len == CMSG_LEN(sizeof(time))) {
                memcpy(&time, CMSG_DATA(header), sizeof(time));
#ifdef __APPLE__
                *timestamp = (KernelTimespec){.sec = time.tv_sec, .nsec = (int64_t)time.tv_usec * 1000};
#else
                *timestamp = (KernelTimespec){.sec = time.tv_sec, .nsec = time.tv_nsec};
#endif
                break;
            }
        }
        return result;
    }
#else
    (void)timestamp;
#endif
    ssize_t result = peer ? recvfrom((int)native, buffer, size, flags, peer, &length)
                          : recv((int)native, buffer, size, flags);
    if (result < 0) return -linux_errno_from_posix(errno);
    if (peer_size) *peer_size = length;
    return result;
}

#ifdef __APPLE__
static int connected_destination(int fd, const struct sockaddr *destination, uint32_t size) {
    struct sockaddr_storage peer = {0};
    socklen_t length = sizeof(peer);
    return destination && (destination->sa_family == AF_INET || destination->sa_family == AF_INET6) &&
           !getpeername(fd, (struct sockaddr *)&peer, &length) &&
           length == size && !memcmp(destination, &peer, size);
}
#endif

int64_t host_socket_send_packet(uintptr_t native, const void *buffer, size_t size, int flags,
                                const void *peer, uint32_t peer_size) {
    ssize_t result = sendto((int)native, buffer, size, flags, peer, peer_size);
    if (result >= 0) return result;
    int error = errno;
#ifdef __APPLE__
    // Darwin rejects an explicit address on a connected datagram socket even when it is its peer.
    if (error == EISCONN && connected_destination((int)native, peer, peer_size)) {
        result = send((int)native, buffer, size, flags);
        return result < 0 ? -linux_errno_from_posix(errno) : result;
    }
#endif
    return -linux_errno_from_posix(error);
}

void host_socket_close(uintptr_t native) { close((int)native); }
