// POSIX host TCP transport for the vdebug GDB/LLDB RSP server (macOS and Linux).
#include "../../core/host_rsp.h"

#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/socket.h>
#include <unistd.h>

static int g_listen_fd = -1;
static int g_client_fd = -1;

int gdb_rsp_host_listen(int port, int diagnostic_fd) {
    int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    struct sockaddr_in addr = {0};
    addr.sin_family = AF_INET;
    addr.sin_port = htons((uint16_t)port);
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    if (bind(fd, (struct sockaddr *)&addr, sizeof(addr)) < 0 || listen(fd, 1) < 0) {
        close(fd);
        return -1;
    }
    g_listen_fd = fd;
    g_client_fd = -1;
    dprintf(diagnostic_fd >= 0 ? diagnostic_fd : 2,
            "vdebug: listening on 127.0.0.1:%d (attach with: lldb -o \"gdb-remote 127.0.0.1:%d\")\n",
            port, port);
    return 0;
}

int gdb_rsp_host_connected(void) { return g_client_fd >= 0; }

int gdb_rsp_host_accept(void) {
    if (g_client_fd >= 0) return 0;
    if (g_listen_fd < 0) return -1;
    int fd;
    do {
        fd = accept(g_listen_fd, NULL, NULL);
    } while (fd < 0 && errno == EINTR);
    if (fd < 0) return -1;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    g_client_fd = fd;
    return 0;
}

int gdb_rsp_host_recv_byte(unsigned char *out) {
    if (g_client_fd < 0) return -1;
    for (;;) {
        ssize_t n = recv(g_client_fd, out, 1, 0);
        if (n == 1) return 0;
        if (n < 0 && errno == EINTR) continue;
        return -1;
    }
}

int gdb_rsp_host_send_all(const void *buf, size_t len) {
    if (g_client_fd < 0) return -1;
    const unsigned char *p = buf;
    while (len > 0) {
        ssize_t n = send(g_client_fd, p, len, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -1;
        }
        if (n == 0) return -1;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

void gdb_rsp_host_close_client(void) {
    if (g_client_fd >= 0) {
        close(g_client_fd);
        g_client_fd = -1;
    }
}

void gdb_rsp_host_forget(void) {
    if (g_client_fd >= 0) close(g_client_fd);
    if (g_listen_fd >= 0) close(g_listen_fd);
    g_client_fd = g_listen_fd = -1;
}

_Noreturn void gdb_rsp_host_kill(void) {
    gdb_rsp_host_close_client();
    _exit(0);
}
