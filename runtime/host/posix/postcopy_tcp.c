#include "host/posix/postcopy_tcp.h"

#include "core/instance/launch.h"
#include "core/linux_errno.h"
#include "core/snapshot/snapshot.h"
#include "host/posix/errno_map.h"

#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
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
    _Atomic int *active;
    _Atomic int *served;
} ServeConnArg;

static void *serve_conn_thread(void *opaque) {
    ServeConnArg *arg = opaque;
    int fd = arg->client_fd;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    TcpFdCtx ctx = {.fd = fd};
    SnapshotPostCopyTransport tr = {
        .read_exact = tcp_read_exact,
        .write_exact = tcp_write_exact,
        .close = NULL,
        .ctx = &ctx,
    };
    (void)snapshot_postcopy_serve(&tr, arg->snapshot, arg->size, arg->head_bytes);
    close(fd);
    atomic_fetch_add_explicit(arg->served, 1, memory_order_acq_rel);
    atomic_fetch_sub_explicit(arg->active, 1, memory_order_acq_rel);
    free(arg);
    return NULL;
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
    if (bind(lfd, res->ai_addr, res->ai_addrlen) < 0 || listen(lfd, 32) < 0) {
        int e = errno;
        freeaddrinfo(res);
        close(lfd);
        if (err && err_cap) snprintf(err, err_cap, "cannot listen on %s:%u: %s", host, (unsigned)port, strerror(e));
        return -linux_errno_from_posix(e);
    }
    freeaddrinfo(res);

    // Detect multi-process SNAPSHOT_SESSION member count so we serve probe + all N member workers.
    unsigned expected_members = 1;
    SnapshotSession *sess = calloc(1, sizeof(*sess));
    if (sess) {
        if (snapshot_session_read(snapshot, size, sess) == 1 && sess->members > 1)
            expected_members = sess->members;
        free(sess);
    }

    fprintf(stderr, "vmia: postcopy serving %zu bytes (%u member%s) on tcp://%s:%u\n",
            size, expected_members, expected_members == 1 ? "" : "s", host, (unsigned)port);
    fflush(stderr);

    _Atomic int active = 0;
    _Atomic int served = 0;
    int idle_ms = 0;
    for (;;) {
        int a = atomic_load_explicit(&active, memory_order_acquire);
        int s = atomic_load_explicit(&served, memory_order_acquire);
        // Exit once all expected members have been served and no connection is active for 1000ms
        // (or 250ms once probe + all N members have completed).
        int grace = s > (int)expected_members ? 250 : 1000;
        if (s >= (int)expected_members && a == 0 && idle_ms >= grace) break;

        struct pollfd pfd = {.fd = lfd, .events = POLLIN};
        int pr = poll(&pfd, 1, s >= (int)expected_members && a == 0 ? 50 : 200);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (pr == 0) {
            if (s >= (int)expected_members && a == 0) idle_ms += 50;
            continue;
        }
        int cfd = accept(lfd, NULL, NULL);
        if (cfd < 0) continue;
        idle_ms = 0;
        ServeConnArg *arg = malloc(sizeof(*arg));
        if (!arg) {
            close(cfd);
            continue;
        }
        *arg = (ServeConnArg){
            .client_fd = cfd, .snapshot = snapshot, .size = size, .head_bytes = head_bytes,
            .active = &active, .served = &served,
        };
        atomic_fetch_add_explicit(&active, 1, memory_order_acq_rel);
        pthread_t th;
        if (pthread_create(&th, NULL, serve_conn_thread, arg) == 0) {
            pthread_detach(th);
        } else {
            atomic_fetch_sub_explicit(&active, 1, memory_order_acq_rel);
            close(cfd);
            free(arg);
        }
    }
    close(lfd);
    return 0;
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
