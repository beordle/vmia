#define _DARWIN_C_SOURCE
#ifndef _POSIX_C_SOURCE
#define _POSIX_C_SOURCE 200809L
#endif
#include "egress.h"
#include "dns.h"
#include "errno_map.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET EgressSocket;
typedef int AddressSize;
typedef WSAPOLLFD EgressPoll;
#define INVALID_EGRESS_SOCKET INVALID_SOCKET
#define close_socket closesocket
#define poll_socket WSAPoll
static int socket_error(void) { return linux_errno_from_wsa(WSAGetLastError()); }
static int network_error(int error) { return linux_errno_from_wsa(error); }
static uint64_t now_ms(void) { return GetTickCount64(); }
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
typedef int EgressSocket;
typedef socklen_t AddressSize;
typedef struct pollfd EgressPoll;
#define INVALID_EGRESS_SOCKET (-1)
#define close_socket close
#define poll_socket poll
static int socket_error(void) { return linux_errno_from_posix(errno); }
static int network_error(int error) { return linux_errno_from_posix(error); }
static uint64_t now_ms(void) {
    struct timespec stamp;
    clock_gettime(CLOCK_MONOTONIC, &stamp);
    return (uint64_t)stamp.tv_sec * 1000 + (unsigned long)stamp.tv_nsec / 1000000;
}
#endif

#include <errno.h>
#include <stdlib.h>
#include <string.h>

enum {
    DIAL_IDLE, DIAL_CONNECTING, DIAL_GREETING, DIAL_METHOD, DIAL_REQUEST,
    DIAL_REPLY, DIAL_NAME_LENGTH, DIAL_BOUND, DIAL_OPEN, DIAL_FAILED,
};

static char proxy_url[VMIA_PROXY_URL_SIZE];
static struct sockaddr_storage proxy_address;

int vmia_egress_configure(const char *url) {
    if (!url) {
        *proxy_url = 0;
        return 0;
    }
    const char *host;
    if (!strncmp(url, "socks5h://", 10)) host = url + 10;
    else if (!strncmp(url, "socks5://", 9)) host = url + 9;
    else return EINVAL;
    int ipv6 = *host == '[';
    if (ipv6) ++host;
    const char *end = strchr(host, ipv6 ? ']' : ':');
    char literal[INET6_ADDRSTRLEN];
    if (!end || end == host || (size_t)(end - host) >= sizeof(literal) ||
        strlen(url) >= sizeof(proxy_url)) return EINVAL;
    memcpy(literal, host, (size_t)(end - host));
    literal[end - host] = 0;
    const char *number = end + ipv6;
    if (*number++ != ':' || *number < '0' || *number > '9') return EINVAL;
    char *rest;
    unsigned long port = strtoul(number, &rest, 10);
    if (*rest || !port || port > UINT16_MAX) return EINVAL;
    struct sockaddr_storage storage = {0};
    if (ipv6) {
        struct sockaddr_in6 *address = (void *)&storage;
        address->sin6_family = AF_INET6;
        address->sin6_port = htons((uint16_t)port);
#ifdef __APPLE__
        address->sin6_len = sizeof(*address);
#endif
        if (inet_pton(AF_INET6, literal, &address->sin6_addr) != 1) return EINVAL;
    } else {
        struct sockaddr_in *address = (void *)&storage;
        address->sin_family = AF_INET;
        address->sin_port = htons((uint16_t)port);
#ifdef __APPLE__
        address->sin_len = sizeof(*address);
#endif
        if (inet_pton(AF_INET, literal, &address->sin_addr) != 1) return EINVAL;
    }
    proxy_address = storage;
    memcpy(proxy_url, url, strlen(url) + 1);
    return 0;
}

const char *vmia_egress_proxy(void) { return *proxy_url ? proxy_url : NULL; }

int vmia_egress_local(const struct sockaddr *address, size_t size) {
    if (!address || size < offsetof(struct sockaddr, sa_data)) return 0;
    if (address->sa_family == AF_UNSPEC) return 1; // Datagram disconnect.
    if (address->sa_family == AF_INET && size >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *ipv4 = (const void *)address;
        return (ntohl(ipv4->sin_addr.s_addr) >> 24) == 127;
    }
    if (address->sa_family == AF_INET6 && size >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *ipv6 = (const void *)address;
        return IN6_IS_ADDR_LOOPBACK(&ipv6->sin6_addr) ||
               (IN6_IS_ADDR_V4MAPPED(&ipv6->sin6_addr) && ipv6->sin6_addr.s6_addr[12] == 127);
    }
    return address->sa_family == AF_UNIX;
}

int vmia_egress_datagram(struct sockaddr *address, size_t size) {
    int error = vmia_dns_route(address, size);
    if (!error && vmia_egress_proxy() && !vmia_egress_local(address, size)) return -LINUX_EACCES;
    return error;
}

static int socks_request(const struct sockaddr *destination, size_t size, unsigned char *request) {
    request[0] = 5;
    request[1] = 1; // CONNECT
    request[2] = 0;
    const void *bytes;
    uint16_t port;
    unsigned count;
    if (destination->sa_family == AF_INET && size >= sizeof(struct sockaddr_in)) {
        const struct sockaddr_in *address = (const void *)destination;
        port = address->sin_port;
        count = 4;
        bytes = &address->sin_addr;
    } else if (destination->sa_family == AF_INET6 && size >= sizeof(struct sockaddr_in6)) {
        const struct sockaddr_in6 *address = (const void *)destination;
        if (address->sin6_scope_id) return -LINUX_EHOSTUNREACH;
        port = address->sin6_port;
        count = IN6_IS_ADDR_V4MAPPED(&address->sin6_addr) ? 4 : 16;
        bytes = address->sin6_addr.s6_addr + (count == 4 ? 12 : 0);
    } else return -LINUX_EAFNOSUPPORT;
    if (!port) return -LINUX_EINVAL;
    request[3] = count == 4 ? 1 : 4;
    memcpy(request + 4, bytes, count);
    memcpy(request + 4 + count, &port, 2);
    return (int)(count + 6);
}

static void stage(VmiaEgressDial *dial, unsigned char phase, unsigned short length) {
    dial->phase = phase;
    dial->offset = 0;
    dial->length = length;
}

static int fail(EgressSocket socket, VmiaEgressDial *dial, int error) {
    dial->phase = DIAL_FAILED;
    dial->error = error;
    shutdown(socket, 2);
    return -error;
}

short vmia_egress_events(const VmiaEgressDial *dial) {
    switch (dial->phase) {
    case DIAL_CONNECTING: case DIAL_GREETING: case DIAL_REQUEST: return POLLOUT;
    case DIAL_METHOD: case DIAL_REPLY: case DIAL_NAME_LENGTH: case DIAL_BOUND: return POLLIN;
    default: return 0;
    }
}

int vmia_egress_remaining(const VmiaEgressDial *dial) {
    uint64_t now = now_ms();
    return now < dial->deadline_ms ? (int)(dial->deadline_ms - now) : 0;
}

int vmia_egress_wait(uintptr_t handle, short events, int milliseconds) {
    EgressPoll poller = {.fd = (EgressSocket)handle, .events = events};
    int result = poll_socket(&poller, 1, milliseconds);
    return result < 0 ? -socket_error() : result;
}

int vmia_egress_step(uintptr_t handle, VmiaEgressDial *dial) {
    EgressSocket socket = (EgressSocket)handle;
    if (!vmia_egress_events(dial)) return dial->phase == DIAL_FAILED ? -dial->error : 0;
    if (!vmia_egress_remaining(dial)) return fail(socket, dial, LINUX_ETIMEDOUT);
    if (dial->phase == DIAL_CONNECTING) {
        int ready = vmia_egress_wait(handle, POLLOUT, 0);
        if (!ready || ready == -LINUX_EINTR) return -LINUX_EINPROGRESS;
        if (ready < 0) return fail(socket, dial, -ready);
        int error = 0;
        AddressSize length = sizeof(error);
        if (getsockopt(socket, SOL_SOCKET, SO_ERROR, (char *)&error, &length))
            return fail(socket, dial, socket_error());
        if (error) return fail(socket, dial, network_error(error));
        stage(dial, DIAL_GREETING, 3);
    }
    while (vmia_egress_events(dial)) {
        int writing = dial->phase == DIAL_GREETING || dial->phase == DIAL_REQUEST;
        char *bytes = (char *)dial->bytes + dial->offset;
        int flags = 0;
#ifdef MSG_NOSIGNAL
        if (writing) flags = MSG_NOSIGNAL;
#endif
        int length = dial->length - dial->offset;
        int count = writing ? send(socket, bytes, length, flags) : recv(socket, bytes, length, 0);
        if (count < 0) {
            int error = socket_error();
            if (error == LINUX_EAGAIN || error == LINUX_EINTR) return -LINUX_EINPROGRESS;
            return fail(socket, dial, error);
        }
        if (!count) return fail(socket, dial, LINUX_ECONNRESET);
        dial->offset += (unsigned short)count;
        if (dial->offset < dial->length) continue;
        switch (dial->phase) {
        case DIAL_GREETING:
            stage(dial, DIAL_METHOD, 2);
            break;
        case DIAL_METHOD:
            if (dial->bytes[0] != 5 || dial->bytes[1] != 0) return fail(socket, dial, LINUX_EACCES);
            memcpy(dial->bytes, dial->request, dial->request_length);
            stage(dial, DIAL_REQUEST, dial->request_length);
            break;
        case DIAL_REQUEST:
            stage(dial, DIAL_REPLY, 4);
            break;
        case DIAL_REPLY: {
            static const int reply_errno[] = {0, LINUX_EIO, LINUX_EACCES, LINUX_ENETUNREACH,
                LINUX_EHOSTUNREACH, LINUX_ECONNREFUSED, LINUX_ETIMEDOUT, LINUX_EOPNOTSUPP, LINUX_EAFNOSUPPORT};
            if (dial->bytes[0] != 5 || dial->bytes[2]) return fail(socket, dial, LINUX_EPROTO);
            unsigned reply = dial->bytes[1];
            if (reply) return fail(socket, dial, reply < sizeof(reply_errno) / sizeof(*reply_errno)
                                               ? reply_errno[reply] : LINUX_EPROTO);
            unsigned type = dial->bytes[3];
            if (type == 1 || type == 4) stage(dial, DIAL_BOUND, type == 1 ? 6 : 18);
            else if (type == 3) stage(dial, DIAL_NAME_LENGTH, 1);
            else return fail(socket, dial, LINUX_EPROTO);
            break;
        }
        case DIAL_NAME_LENGTH:
            stage(dial, DIAL_BOUND, (unsigned short)dial->bytes[0] + 2);
            break;
        case DIAL_BOUND:
            dial->phase = DIAL_OPEN;
            break;
        default: return fail(socket, dial, LINUX_EPROTO);
        }
    }
    return 0;
}

int vmia_egress_begin(uintptr_t handle, int family, const struct sockaddr *destination,
                      size_t size, VmiaEgressDial *dial, unsigned timeout_ms) {
    if (!vmia_egress_proxy()) return -LINUX_EACCES;
    EgressSocket socket = (EgressSocket)handle;
    int length = socks_request(destination, size, dial->request);
    if (length < 0) return length;
    dial->request_length = (unsigned char)length;
    memcpy(dial->bytes, "\005\001\000", 3);
    dial->deadline_ms = now_ms() + timeout_ms;
    struct sockaddr_storage address = proxy_address;
    if (family == AF_INET6 && address.ss_family == AF_INET) {
        const struct sockaddr_in *from = (const void *)&proxy_address;
        struct sockaddr_in6 *to = (void *)&address;
        memset(to, 0, sizeof(*to));
        to->sin6_family = AF_INET6;
        to->sin6_port = from->sin_port;
#ifdef __APPLE__
        to->sin6_len = sizeof(*to);
#endif
        to->sin6_addr.s6_addr[10] = to->sin6_addr.s6_addr[11] = 0xff;
        memcpy(to->sin6_addr.s6_addr + 12, &from->sin_addr, 4);
    }
    if (family != address.ss_family) return -LINUX_EAFNOSUPPORT;
    AddressSize address_size = family == AF_INET ? sizeof(struct sockaddr_in) : sizeof(struct sockaddr_in6);
    if (connect(socket, (const struct sockaddr *)&address, address_size)) {
        int error = socket_error();
        if (error != LINUX_EINPROGRESS && error != LINUX_EAGAIN) return fail(socket, dial, error);
        stage(dial, DIAL_CONNECTING, 0);
    } else stage(dial, DIAL_GREETING, 3);
    return vmia_egress_step(handle, dial);
}

uintptr_t vmia_egress_open(const struct sockaddr *destination, size_t size, unsigned timeout_ms) {
    if (!vmia_egress_proxy()) return UINTPTR_MAX;
    int family = proxy_address.ss_family;
    EgressSocket handle = socket(family, SOCK_STREAM, IPPROTO_TCP);
    if (handle == INVALID_EGRESS_SOCKET) return UINTPTR_MAX;
#ifdef _WIN32
    u_long enabled = 1;
    int error = ioctlsocket(handle, FIONBIO, &enabled) ||
                !SetHandleInformation((HANDLE)handle, HANDLE_FLAG_INHERIT, 0);
#else
    int error = fcntl(handle, F_SETFD, FD_CLOEXEC) || fcntl(handle, F_SETFL, O_NONBLOCK);
#ifdef SO_NOSIGPIPE
    int enabled = 1;
    if (!error) error = setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
#endif
    if (!error) {
        VmiaEgressDial dial = {0};
        error = vmia_egress_begin((uintptr_t)handle, family, destination, size, &dial, timeout_ms);
        while (error == -LINUX_EINPROGRESS) {
            int ready = vmia_egress_wait((uintptr_t)handle, vmia_egress_events(&dial), vmia_egress_remaining(&dial));
            error = ready < 0 && ready != -LINUX_EINTR ? ready : vmia_egress_step((uintptr_t)handle, &dial);
        }
    }
    if (!error) return (uintptr_t)handle;
    close_socket(handle);
    return UINTPTR_MAX;
}
