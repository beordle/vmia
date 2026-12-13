// Shared POSIX / WinSock2 TCP transport for Post-copy Live Migration (core/snapshot/postcopy.h).
#include "host/common/postcopy_tcp.h"

#include "core/instance/launch.h"
#include "core/linux_errno.h"
#include "core/snapshot/snapshot.h"

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET PcSocket;
#define PC_INVALID INVALID_SOCKET
#define pc_close(s) closesocket(s)
#define pc_socket socket
static void pc_ensure_net(void) {
    static LONG initialized = 0;
    if (InterlockedCompareExchange(&initialized, 1, 0) == 0) {
        WSADATA wsa;
        (void)WSAStartup(MAKEWORD(2, 2), &wsa);
    }
}
#else
#include <arpa/inet.h>
#include <errno.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>
#include "host/common/host_socket.h"
typedef int PcSocket;
#define PC_INVALID (-1)
#define pc_close(s) close(s)
// The worker's own sockets, which a caged worker gets from its broker (host/common/host_socket.h).
#define pc_socket host_socket
static void pc_ensure_net(void) {}
#endif

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PcSocket sock;
} PcTcpCtx;

static int tcp_read_exact(void *opaque, void *out, size_t len) {
    PcTcpCtx *c = opaque;
    char *p = out;
    size_t done = 0;
    while (done < len) {
        size_t rem = len - done;
#ifdef _WIN32
        int chunk = rem > (1u << 20) ? (int)(1u << 20) : (int)rem;
        int n = recv(c->sock, p + done, chunk, 0);
        if (n <= 0) return -LINUX_ECONNRESET;
#else
        ssize_t n = recv(c->sock, p + done, rem, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -LINUX_ECONNRESET;
        }
        if (n == 0) return -LINUX_ECONNRESET;
#endif
        done += (size_t)n;
    }
    return 0;
}

static int tcp_write_exact(void *opaque, const void *data, size_t len) {
    PcTcpCtx *c = opaque;
    const char *p = data;
    size_t done = 0;
    while (done < len) {
        size_t rem = len - done;
#ifdef _WIN32
        int chunk = rem > (1u << 20) ? (int)(1u << 20) : (int)rem;
        int n = send(c->sock, p + done, chunk, 0);
        if (n <= 0) return -LINUX_EPIPE;
#else
        ssize_t n = send(c->sock, p + done, rem, 0);
        if (n < 0) {
            if (errno == EINTR) continue;
            return -LINUX_EPIPE;
        }
        if (n == 0) return -LINUX_EPIPE;
#endif
        done += (size_t)n;
    }
    return 0;
}

static void tcp_close(void *opaque) {
    PcTcpCtx *c = opaque;
    if (!c) return;
    if (c->sock != PC_INVALID) pc_close(c->sock);
    free(c);
}

typedef struct {
    PcSocket sock;
    const unsigned char *snapshot;
    size_t size;
    size_t head_bytes;
#ifdef _WIN32
    LONG *active;
    LONG *served;
#else
    _Atomic int *active;
    _Atomic int *served;
#endif
} ServeConnArg;

static void serve_conn_run(ServeConnArg *arg) {
    PcSocket fd = arg->sock;
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    PcTcpCtx ctx = {.sock = fd};
    SnapshotPostCopyTransport tr = {
        .read_exact = tcp_read_exact,
        .write_exact = tcp_write_exact,
        .close = NULL,
        .ctx = &ctx,
    };
    (void)snapshot_postcopy_serve(&tr, arg->snapshot, arg->size, arg->head_bytes);
    pc_close(fd);
#ifdef _WIN32
    InterlockedIncrement(arg->served);
    InterlockedDecrement(arg->active);
#else
    atomic_fetch_add_explicit(arg->served, 1, memory_order_acq_rel);
    atomic_fetch_sub_explicit(arg->active, 1, memory_order_acq_rel);
#endif
    free(arg);
}

#ifdef _WIN32
static DWORD WINAPI serve_conn_thread(LPVOID opaque) {
    serve_conn_run(opaque);
    return 0;
}
#else
static void *serve_conn_thread(void *opaque) {
    serve_conn_run(opaque);
    return NULL;
}
#endif

int host_postcopy_serve_tcp(const char *bind_addr, const unsigned char *snapshot, size_t size,
                            size_t head_bytes, char *err, size_t err_cap) {
    pc_ensure_net();
    char host[256];
    uint16_t port = 0;
    if (snapshot_postcopy_parse_tcp(bind_addr, host, sizeof(host), &port)) {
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
    PcSocket lfd = pc_socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (lfd == PC_INVALID) {
        freeaddrinfo(res);
        if (err && err_cap) snprintf(err, err_cap, "cannot create postcopy socket");
        return -LINUX_EIO;
    }
    int one = 1;
    (void)setsockopt(lfd, SOL_SOCKET, SO_REUSEADDR, (const char *)&one, sizeof(one));
    if (bind(lfd, res->ai_addr, (int)res->ai_addrlen) != 0 || listen(lfd, 32) != 0) {
        freeaddrinfo(res);
        pc_close(lfd);
        if (err && err_cap) snprintf(err, err_cap, "cannot listen on %s:%u", host, (unsigned)port);
        return -LINUX_EADDRINUSE;
    }
    freeaddrinfo(res);

    unsigned expected_members = snapshot_postcopy_expected_members(snapshot, size);
    fprintf(stderr, "vmia: postcopy serving %zu bytes (%u member%s) on tcp://%s:%u\n",
            size, expected_members, expected_members == 1 ? "" : "s", host, (unsigned)port);
    fflush(stderr);

#ifdef _WIN32
    LONG active = 0, served = 0;
#else
    _Atomic int active = 0, served = 0;
#endif
    int idle_ms = 0;
    for (;;) {
#ifdef _WIN32
        int a = (int)InterlockedCompareExchange(&active, 0, 0);
        int s = (int)InterlockedCompareExchange(&served, 0, 0);
#else
        int a = atomic_load_explicit(&active, memory_order_acquire);
        int s = atomic_load_explicit(&served, memory_order_acquire);
#endif
        if (snapshot_postcopy_server_done(expected_members, s, a, idle_ms)) break;

        int wait_ms = (s > 0 && a == 0) ? 50 : 200;
#ifdef _WIN32
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(lfd, &rfds);
        struct timeval tv = {.tv_sec = 0, .tv_usec = wait_ms * 1000};
        int pr = select(0, &rfds, NULL, NULL, &tv);
        if (pr < 0) break;
#else
        struct pollfd pfd = {.fd = lfd, .events = POLLIN};
        int pr = poll(&pfd, 1, wait_ms);
        if (pr < 0) {
            if (errno == EINTR) continue;
            break;
        }
#endif
        if (pr == 0) {
            if (s > 0 && a == 0) idle_ms += 50;
            continue;
        }
        PcSocket cfd = accept(lfd, NULL, NULL);
        if (cfd == PC_INVALID) continue;
        idle_ms = 0;
        ServeConnArg *arg = malloc(sizeof(*arg));
        if (!arg) {
            pc_close(cfd);
            continue;
        }
        *arg = (ServeConnArg){
            .sock = cfd, .snapshot = snapshot, .size = size, .head_bytes = head_bytes,
            .active = &active, .served = &served,
        };
#ifdef _WIN32
        InterlockedIncrement(&active);
        HANDLE th = CreateThread(NULL, 0, serve_conn_thread, arg, 0, NULL);
        if (th) {
            CloseHandle(th);
        } else {
            InterlockedDecrement(&active);
            pc_close(cfd);
            free(arg);
        }
#else
        atomic_fetch_add_explicit(&active, 1, memory_order_acq_rel);
        pthread_t th;
        if (pthread_create(&th, NULL, serve_conn_thread, arg) == 0) {
            pthread_detach(th);
        } else {
            atomic_fetch_sub_explicit(&active, 1, memory_order_acq_rel);
            pc_close(cfd);
            free(arg);
        }
#endif
    }
    pc_close(lfd);
    return 0;
}

int host_postcopy_serve_file_tcp(const char *bind_addr, const char *path,
                                 char *err, size_t err_cap) {
#ifdef _WIN32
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
    int rc = host_postcopy_serve_tcp(bind_addr, data, (size_t)fsz.QuadPart, 0, err, err_cap);
    UnmapViewOfFile(data);
    return rc;
#else
    int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) {
        if (err && err_cap) snprintf(err, err_cap, "cannot open captured snapshot %s", path);
        return -LINUX_ENOENT;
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
    int rc = host_postcopy_serve_tcp(bind_addr, (const unsigned char *)data, size, 0, err, err_cap);
    munmap(data, size);
    return rc;
#endif
}

int host_postcopy_connect_tcp(const char *url, SnapshotSource *out_source,
                              SnapshotPostCopySource *backing, char *err, size_t err_cap) {
    pc_ensure_net();
    char host[256];
    uint16_t port = 0;
    if (snapshot_postcopy_parse_tcp(url, host, sizeof(host), &port)) {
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
    PcSocket fd = pc_socket(res->ai_family, res->ai_socktype, res->ai_protocol);
    if (fd == PC_INVALID) {
        freeaddrinfo(res);
        if (err && err_cap) snprintf(err, err_cap, "cannot create socket");
        return -LINUX_EIO;
    }
    if (connect(fd, res->ai_addr, (int)res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        pc_close(fd);
        if (err && err_cap) snprintf(err, err_cap, "cannot connect to %s:%u", host, (unsigned)port);
        return -LINUX_ECONNREFUSED;
    }
    freeaddrinfo(res);
    int one = 1;
    (void)setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, (const char *)&one, sizeof(one));
    PcTcpCtx *ctx = malloc(sizeof(*ctx));
    if (!ctx) {
        pc_close(fd);
        return -LINUX_ENOMEM;
    }
    ctx->sock = fd;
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
    return host_postcopy_serve_file_tcp(address, snapshot_file, message, capacity);
}
