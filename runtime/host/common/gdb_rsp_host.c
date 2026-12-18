// Shared POSIX / WinSock2 TCP transport for the vdebug GDB/LLDB RSP server.
#include "core/host_rsp.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
typedef SOCKET RspSocket;
#define RSP_INVALID INVALID_SOCKET
#define rsp_close(s) closesocket(s)
#define rsp_socket socket
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <unistd.h>
#include "host/common/host_socket.h"
typedef int RspSocket;
#define RSP_INVALID (-1)
#define rsp_close(s) close(s)
// The worker's own sockets, which a caged worker gets from its broker (host/common/host_socket.h).
#define rsp_socket host_socket
#endif

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static RspSocket g_listen_fd = RSP_INVALID;
static RspSocket g_client_fd = RSP_INVALID;

#include <errno.h>
int gdb_rsp_host_listen(int port, int diagnostic_fd) {
#ifdef _WIN32
    (void)diagnostic_fd;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return -1;
#endif
    RspSocket fd = rsp_socket(AF_INET, SOCK_STREAM, 0);
    if (fd == RSP_INVALID) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) {
#ifdef _WIN32
        int in_use = (WSAGetLastError() == WSAEADDRINUSE);
#else
        int in_use = (errno == EADDRINUSE);
#endif
        rsp_close(fd);
        return in_use ? 1 : -1;
    }
    if (listen(fd, 1) != 0) {
        rsp_close(fd);
        return -1;
    }
    g_listen_fd = fd;
    g_client_fd = RSP_INVALID;
    int announced = port;
#ifndef _WIN32
    if (port == 0) {
        struct sockaddr_in bound = {0};
        socklen_t blen = sizeof(bound);
        if (getsockname(fd, (struct sockaddr *)&bound, &blen) == 0) announced = ntohs(bound.sin_port);
    }
#endif
#ifdef _WIN32
    fprintf(stderr, "vdebug: listening on 127.0.0.1:%d (attach with: lldb -o \"gdb-remote 127.0.0.1:%d\")\n",
            announced, announced);
#else
    dprintf(diagnostic_fd >= 0 ? diagnostic_fd : 2,
            "vdebug: listening on 127.0.0.1:%d (attach with: lldb -o \"gdb-remote 127.0.0.1:%d\")\n",
            announced, announced);
#endif
    return 0;
}

int gdb_rsp_host_connected(void) { return g_client_fd != RSP_INVALID; }

int gdb_rsp_host_accept(void) {
    if (g_client_fd != RSP_INVALID) return 0;
    if (g_listen_fd == RSP_INVALID) return -1;
    RspSocket fd;
#ifdef _WIN32
    fd = accept(g_listen_fd, NULL, NULL);
#else
    do {
        fd = accept(g_listen_fd, NULL, NULL);
    } while (fd < 0 && errno == EINTR);
#endif
    if (fd == RSP_INVALID) return -1;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    g_client_fd = fd;
    return 0;
}

int gdb_rsp_host_recv_byte(unsigned char *out) {
    if (g_client_fd == RSP_INVALID) return -1;
    for (;;) {
#ifdef _WIN32
        int n = recv(g_client_fd, (char *)out, 1, 0);
        return n == 1 ? 0 : -1;
#else
        ssize_t n = recv(g_client_fd, out, 1, 0);
        if (n == 1) return 0;
        if (n < 0 && errno == EINTR) continue;
        return -1;
#endif
    }
}

int gdb_rsp_host_send_all(const void *buf, size_t len) {
    if (g_client_fd == RSP_INVALID) return -1;
    const char *p = buf;
    while (len > 0) {
#ifdef _WIN32
        int n = send(g_client_fd, p, (int)len, 0);
        if (n <= 0) return -1;
#else
        ssize_t n = send(g_client_fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
#endif
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

void gdb_rsp_host_close_client(void) {
    if (g_client_fd != RSP_INVALID) {
        rsp_close(g_client_fd);
        g_client_fd = RSP_INVALID;
    }
}

void gdb_rsp_host_forget(void) {
#ifndef _WIN32
    if (g_client_fd != RSP_INVALID) rsp_close(g_client_fd);
    if (g_listen_fd != RSP_INVALID) rsp_close(g_listen_fd);
#endif
    g_client_fd = g_listen_fd = RSP_INVALID;
}

_Noreturn void gdb_rsp_host_kill(void) {
    gdb_rsp_host_close_client();
#ifdef _WIN32
    _Exit(0);
#else
    _exit(0);
#endif
}
