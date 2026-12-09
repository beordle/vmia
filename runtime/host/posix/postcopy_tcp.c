#include "host/posix/postcopy_tcp.h"

#include "core/instance/launch.h"
#include "core/linux_errno.h"
#include "host/posix/errno_map.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

typedef struct {
    int fd;
} TcpFdCtx;

static int tcp_read_exact(void *opaque, void *out, size_t len) {
    TcpFdCtx *c = opaque;
    unsigned char *p = out;
    size_t done = 0;
    while (done < len) {
        ssize_t n = recv(c->fd, p + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -linux_errno_from_posix(errno);
        }
        if (n == 0) return -LINUX_ECONNRESET;
        done += (size_t)n;
    }
    return 0;
}

static int tcp_write_exact(void *opaque, const void *data, size_t len) {
    TcpFdCtx *c = opaque;
    const unsigned char *p = data;
    size_t done = 0;
    while (done < len) {
        ssize_t n = send(c->fd, p + done, len - done, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -linux_errno_from_posix(errno);
        }
        if (n == 0) return -LINUX_EPIPE;
        done += (size_t)n;
    }
    return 0;
}

static void tcp_close(void *opaque) {
    TcpFdCtx *c = opaque;
    if (!c) return;
    if (c->fd >= 0) close(c->fd);
    free(c);
}

int posix_postcopy_parse_tcp(const char *url, char *host, size_t host_cap, uint16_t *port) {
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
    int client_fd;
    const unsigned char *snapshot;
    size_t size;
    size_t head_bytes;
    _Atomic int *done_flag;
    int listen_fd;
} ServeConnArg;

static int serve_one_conn(int fd, const unsigned char *snapshot, size_t size, size_t head_bytes, int *saw_done) {
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    TcpFdCtx ctx = {.fd = fd};
    SnapshotPostCopyTransport tr = {
        .read_exact = tcp_read_exact,
        .write_exact = tcp_write_exact,
        .close = NULL,
        .ctx = &ctx,
    };
    // Wrap OP_DONE detection via a tiny peek/handshake inside snapshot_postcopy_serve:
    // snapshot_postcopy_serve returns 0 on OP_DONE or EOF; we detect OP_DONE by checking whether
    // the peer stayed open after receiving the 1-byte ack (or simply treat any fetch connection
    // that requested >= 1 page or sent OP_DONE as completing the migration).
    (void)saw_done;
    int err = snapshot_postcopy_serve(&tr, snapshot, size, head_bytes);
    close(fd);
    return err;
}

int posix_postcopy_serve_tcp(const char *bind_addr, const unsigned char *snapshot, size_t size,
                             size_t head_bytes, char *err, size_t err_cap) {
    char host[256];
    uint16_t port = 0;
    if (posix_postcopy_parse_tcp(bind_addr, host, sizeof(host), &port)) {
        if (err && err_cap) snprintf(err, err_cap, "invalid postcopy address %s (expected tcp://HOST:PORT)", bind_addr);
        return -LINUX_EINVAL;
    }
    struct addrinfo hints = {.ai_family = AF_UNSPEC, .ai_socktype = SOCK_STREAM, .ai_flags = AI_PASSIVE};
    struct addrinfo *res = NULL;
    char port_str[16];
    snprintf(port_str, sizeof(port_str), "%u", (unsigned)port);
    if (getaddrinfo(host, port_str, &hints, &res) != 0 || !res) {
        if (err && err_cap) snprintf(err, err_cap, "cannot resolve %s:%u", host, (unsigned)port);
        return -LINUX_EINVAL;
    }
    int lfd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (lfd < 0) {
        freeaddrinfo(res);
        if (err && err_cap) snprintf(err, err_cap, "cannot create postcopy socket");
        return -linux_errno_from_posix(errno);
    }
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (bind(lfd, res->ai_addr, res->ai_addrlen) < 0 || listen(lfd, 16) < 0) {
        int e = errno;
        freeaddrinfo(res);
        close(lfd);
        if (err && err_cap) snprintf(err, err_cap, "cannot listen on %s:%u: %s", host, (unsigned)port, strerror(e));
        return -linux_errno_from_posix(e);
    }
    freeaddrinfo(res);

    fprintf(stderr, "vmia: postcopy serving %zu bytes on tcp://%s:%u\n", size, host, (unsigned)port);
    fflush(stderr);

    // Accept one connection (or probe + worker if probe closes before fetching) and serve VMIAPC01.
    int cfd = accept(lfd, NULL, NULL);
    close(lfd);
    if (cfd < 0) {
        int e = errno;
        if (err && err_cap) snprintf(err, err_cap, "postcopy accept failed: %s", strerror(e));
        return -linux_errno_from_posix(e);
    }
    int saw_done = 0;
    int rc = serve_one_conn(cfd, snapshot, size, head_bytes, &saw_done);
    if (rc && err && err_cap) snprintf(err, err_cap, "postcopy transfer failed (errno %d)", -rc);
    return rc;
}

int posix_postcopy_serve_file_tcp(const char *bind_addr, const char *path,
                                  char *err, size_t err_cap) {
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err && err_cap) snprintf(err, err_cap, "cannot open captured snapshot %s", path);
        return -linux_errno_from_posix(errno);
    }
    struct stat st;
    if (fstat(fd, &st) || st.st_size <= 0) {
        close(fd);
        if (err && err_cap) snprintf(err, err_cap, "empty snapshot file %s", path);
        return -LINUX_EINVAL;
    }
    size_t size = (size_t)st.st_size;
    void *data = mmap(NULL, size, PROT_READ, MAP_PRIVATE, fd, 0);
    close(fd);
    if (data == MAP_FAILED) {
        if (err && err_cap) snprintf(err, err_cap, "cannot map snapshot file %s", path);
        return -LINUX_ENOMEM;
    }
    int rc = posix_postcopy_serve_tcp(bind_addr, (const unsigned char *)data, size, 0, err, err_cap);
    munmap(data, size);
    return rc;
}

int posix_postcopy_connect_tcp(const char *url, SnapshotSource *out_source,
                               SnapshotPostCopySource *backing, char *err, size_t err_cap) {
    char host[256];
    uint16_t port = 0;
    if (posix_postcopy_parse_tcp(url, host, sizeof(host), &port)) {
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
    int fd = socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd < 0) {
        int e = errno;
        freeaddrinfo(res);
        if (err && err_cap) snprintf(err, err_cap, "cannot create socket: %s", strerror(e));
        return -linux_errno_from_posix(e);
    }
    if (connect(fd, res->ai_addr, res->ai_addrlen) < 0) {
        int e = errno;
        freeaddrinfo(res);
        close(fd);
        if (err && err_cap) snprintf(err, err_cap, "cannot connect to %s:%u: %s", host, (unsigned)port, strerror(e));
        return -linux_errno_from_posix(e);
    }
    freeaddrinfo(res);
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    TcpFdCtx *ctx = malloc(sizeof(*ctx));
    if (!ctx) {
        close(fd);
        return -LINUX_ENOMEM;
    }
    ctx->fd = fd;
    SnapshotPostCopyTransport tr = {
        .read_exact = tcp_read_exact,
        .write_exact = tcp_write_exact,
        .close = tcp_close,
        .ctx = ctx,
    };
    int rc = snapshot_postcopy_client_init(out_source, backing, tr);
    if (rc) {
        tcp_close(ctx);
        if (err && err_cap) snprintf(err, err_cap, "postcopy handshake with %s failed (errno %d)", url, -rc);
    }
    return rc;
}

int instance_postcopy_serve(const char *address, const char *snapshot_file, char *message, size_t capacity) {
    return posix_postcopy_serve_file_tcp(address, snapshot_file, message, capacity);
}
