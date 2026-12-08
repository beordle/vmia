// Windows WinSock2 host TCP transport for the vdebug GDB/LLDB RSP server.
#include "../../core/host_rsp.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static SOCKET g_listen_fd = INVALID_SOCKET;
static SOCKET g_client_fd = INVALID_SOCKET;

int gdb_rsp_host_listen(int port, int diagnostic_fd) {
    (void)diagnostic_fd;
    WSADATA wsa;
    if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) return -1;
    SOCKET fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd == INVALID_SOCKET) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) != 0 || listen(fd, 1) != 0) {
        closesocket(fd);
        return -1;
    }
    g_listen_fd = fd;
    g_client_fd = INVALID_SOCKET;
    fprintf(stderr, "vdebug: listening on 127.0.0.1:%d (attach with: lldb -o \"gdb-remote 127.0.0.1:%d\")\n",
            port, port);
    return 0;
}

int gdb_rsp_host_connected(void) { return g_client_fd != INVALID_SOCKET; }

int gdb_rsp_host_accept(void) {
    if (g_client_fd != INVALID_SOCKET) return 0;
    if (g_listen_fd == INVALID_SOCKET) return -1;
    SOCKET fd = accept(g_listen_fd, NULL, NULL);
    if (fd == INVALID_SOCKET) return -1;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    g_client_fd = fd;
    return 0;
}

int gdb_rsp_host_recv_byte(unsigned char *out) {
    if (g_client_fd == INVALID_SOCKET) return -1;
    int n = recv(g_client_fd, (char *)out, 1, 0);
    return n == 1 ? 0 : -1;
}

int gdb_rsp_host_send_all(const void *buf, size_t len) {
    if (g_client_fd == INVALID_SOCKET) return -1;
    const char *p = buf;
    while (len > 0) {
        int n = send(g_client_fd, p, (int)len, 0);
        if (n <= 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

void gdb_rsp_host_close_client(void) {
    if (g_client_fd != INVALID_SOCKET) {
        closesocket(g_client_fd);
        g_client_fd = INVALID_SOCKET;
    }
}

// A Windows fork child is a host process of its own (host/win32/fork.h), which inherits no socket.
void gdb_rsp_host_forget(void) { g_client_fd = g_listen_fd = INVALID_SOCKET; }

_Noreturn void gdb_rsp_host_kill(void) {
    gdb_rsp_host_close_client();
    _Exit(0);
}
