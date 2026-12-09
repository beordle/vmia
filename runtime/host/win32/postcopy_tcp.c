#include "host/win32/postcopy_tcp.h"

#include "core/instance/launch.h"
#include "core/linux_errno.h"
#include "core/snapshot/snapshot.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void ensure_wsa(void) {
    static LONG initialized = 0;
    if (InterlockedCompareExchange(&initialized, 1, 0) == 0) {
        WSADATA wsa;
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}

typedef struct {
    SOCKET sock;
} WinTcpCtx;

static int win_tcp_read_exact(void *opaque, void *out, size_t len) {
    WinTcpCtx *c = opaque;
    char *p = out;
    size_t done = 0;
    while (done < len) {
        int chunk = (len - done) > (1u << 20) ? (int)(1u << 20) : (int)(len - done);
        int n = recv(c->sock, p + done, chunk, 0);
        if (n <= 0) return -LINUX_ECONNRESET;
        done += (size_t)n;
    }
    return 0;
}

static int win_tcp_write_exact(void *opaque, const void *data, size_t len) {
    WinTcpCtx *c = opaque;
    const char *p = data;
    size_t done = 0;
    while (done < len) {
        int chunk = (len - done) > (1u << 20) ? (int)(1u << 20) : (int)(len - done);
        int n = send(c->sock, p + done, chunk, 0);
        if (n <= 0) return -LINUX_EPIPE;
        done += (size_t)n;
    }
    return 0;
}

static void win_tcp_close(void *opaque) {
    WinTcpCtx *c = opaque;
    if (!c) return;
    if (c->sock != INVALID_SOCKET) closesocket(c->sock);
    free(c);
}

static int parse_tcp(const char *url, char *host, size_t host_cap, uint16_t *port) {
    if (!url || !host || !host_cap || !port) return -LINUX_EINVAL;
    const char *p = url;
    if (!strncmp(p, "tcp://", 6)) p += 6;
    const char *colon = strrchr(p, ':');
    if (!colon || colon == p || !colon[1]) return -LINUX_EINVAL;
    size_t hlen = (size_t)(colon - p);
    if (hlen >= host_cap) return -LINUX_EINVAL;
    memcpy(host, p, hlen);
    host[hlen] = 0;
    char *end = NULL;
    unsigned long v = strtoul(colon + 1, &end, 10);
    if (!end || *end || v == 0 || v > 65535) return -LINUX_EINVAL;
    *port = (uint16_t)v;
    return 0;
}

typedef struct {
    SOCKET sock;
    const unsigned char *snapshot;
    size_t size;
    LONG *active;
    LONG *served;
} WinServeArg;

static DWORD WINAPI win_serve_thread(LPVOID opaque) {
    WinServeArg *arg = opaque;
    int one = 1;
    (void)setsockopt(arg->sock, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    WinTcpCtx ctx = {.sock = arg->sock};
    SnapshotPostCopyTransport tr = {
        .read_exact = win_tcp_read_exact,
        .write_exact = win_tcp_write_exact,
        .close = NULL,
        .ctx = &ctx,
    };
    (void)snapshot_postcopy_serve(&tr, arg->snapshot, arg->size, 0);
    closesocket(arg->sock);
    InterlockedIncrement(arg->served);
    InterlockedDecrement(arg->active);
    free(arg);
    return 0;
}

int win32_postcopy_serve_file_tcp(const char *bind_addr, const char *path,
                                  char *err, size_t err_cap) {
    ensure_wsa();
    char host[256];
    uint16_t port = 0;
    if (parse_tcp(bind_addr, host, sizeof(host), &port)) {
        if (err && err_cap) snprintf(err, err_cap, "invalid postcopy address %s", bind_addr);
        return -LINUX_EINVAL;
    }
    HANDLE fh = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (fh == INVALID_HANDLE_VALUE) {
        if (err && err_cap) snprintf(err, err_cap, "cannot open snapshot %s", path);
        return -LINUX_ENOENT;
    }
    LARGE_INTEGER fsz;
    if (!GetFileSizeEx(fh, &fsz) || fsz.QuadPart <= 0) {
        CloseHandle(fh);
        if (err && err_cap) snprintf(err, err_cap, "empty snapshot %s", path);
        return -LINUX_EINVAL;
    }
    HANDLE mh = CreateFileMappingW(fh, NULL, PAGE_READONLY, 0, 0, NULL);
    CloseHandle(fh);
    const unsigned char *data = mh ? MapViewOfFile(mh, FILE_MAP_READ, 0, 0, (SIZE_T)fsz.QuadPart) : NULL;
    if (mh) CloseHandle(mh);
    if (!data) {
        if (err && err_cap) snprintf(err, err_cap, "cannot map snapshot %s", path);
        return -LINUX_ENOMEM;
    }
    size_t size = (size_t)fsz.QuadPart;

    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE};
    struct addrinfo *res = NULL;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        UnmapViewOfFile(data);
        if (err && err_cap) snprintf(err, err_cap, "cannot resolve %s:%u", host, (unsigned)port);
        return -LINUX_EINVAL;
    }
    SOCKET lfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (lfd == INVALID_SOCKET) {
        freeaddrinfo(res);
        UnmapViewOfFile(data);
        return -LINUX_EIO;
    }
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    if (bind(lfd, res->ai_addr, (int)res->ai_addrlen) != 0 || listen(lfd, 32) != 0) {
        freeaddrinfo(res);
        closesocket(lfd);
        UnmapViewOfFile(data);
        if (err && err_cap) snprintf(err, err_cap, "cannot listen on %s:%u", host, (unsigned)port);
        return -LINUX_EADDRINUSE;
    }
    freeaddrinfo(res);

    unsigned expected = 1;
    SnapshotSession *sess = calloc(1, sizeof(*sess));
    if (sess) {
        if (snapshot_session_read(data, size, sess) == 1 && sess->members > 1) expected = sess->members;
        free(sess);
    }
    fprintf(stderr, "vmia: postcopy serving %zu bytes (%u member%s) on tcp://%s:%u\n",
            size, expected, expected == 1 ? "" : "s", host, (unsigned)port);
    fflush(stderr);

    LONG active = 0, served = 0;
    int idle_ms = 0;
    for (;;) {
        LONG a = InterlockedCompareExchange(&active, 0, 0);
        LONG s = InterlockedCompareExchange(&served, 0, 0);
        int grace = s > (LONG)expected ? 250 : 1000;
        if (s >= (LONG)expected && a == 0 && idle_ms >= grace) break;
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(lfd, &rfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = (s >= (LONG)expected && a == 0) ? 50000 : 200000};
        int r = select(0, &rfds, NULL, NULL, &tv);
        if (r < 0) break;
        if (r == 0) {
            if (s >= (LONG)expected && a == 0) idle_ms += 50;
            continue;
        }
        SOCKET cfd = accept(lfd, NULL, NULL);
        if (cfd == INVALID_SOCKET) continue;
        idle_ms = 0;
        WinServeArg *arg = malloc(sizeof(*arg));
        if (!arg) { closesocket(cfd); continue; }
        *arg = (WinServeArg){.sock = cfd, .snapshot = data, .size = size, .active = &active, .served = &served};
        InterlockedIncrement(&active);
        HANDLE th = CreateThread(NULL, 0, win_serve_thread, arg, 0, NULL);
        if (th) CloseHandle(th);
        else { InterlockedDecrement(&active); closesocket(cfd); free(arg); }
    }
    closesocket(lfd);
    UnmapViewOfFile(data);
    return 0;
}

int win32_postcopy_connect_tcp(const char *url, SnapshotSource *out_source,
                               SnapshotPostCopySource *backing, char *err, size_t err_cap) {
    ensure_wsa();
    char host[256];
    uint16_t port = 0;
    if (parse_tcp(url, host, sizeof(host), &port)) {
        if (err && err_cap) snprintf(err, err_cap, "invalid postcopy URL %s", url);
        return -LINUX_EINVAL;
    }
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM};
    struct addrinfo *res = NULL;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        if (err && err_cap) snprintf(err, err_cap, "cannot resolve %s:%u", host, (unsigned)port);
        return -LINUX_EHOSTUNREACH;
    }
    SOCKET fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd == INVALID_SOCKET) {
        freeaddrinfo(res);
        return -LINUX_EIO;
    }
    if (connect(fd, res->ai_addr, (int)res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        closesocket(fd);
        if (err && err_cap) snprintf(err, err_cap, "cannot connect to %s:%u", host, (unsigned)port);
        return -LINUX_ECONNREFUSED;
    }
    freeaddrinfo(res);
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    WinTcpCtx *ctx = malloc(sizeof(*ctx));
    if (!ctx) { closesocket(fd); return -LINUX_ENOMEM; }
    ctx->sock = fd;
    SnapshotPostCopyTransport tr = {
        .read_exact = win_tcp_read_exact,
        .write_exact = win_tcp_write_exact,
        .close = win_tcp_close,
        .ctx = ctx,
    };
    int rc = snapshot_postcopy_client_init(out_source, backing, tr);
    if (rc) {
        win_tcp_close(ctx);
        if (err && err_cap) snprintf(err, err_cap, "postcopy handshake failed (errno %d)", -rc);
    }
    return rc;
}

int instance_postcopy_serve(const char *address, const char *snapshot_file, char *message, size_t capacity) {
    return win32_postcopy_serve_file_tcp(address, snapshot_file, message, capacity);
}
