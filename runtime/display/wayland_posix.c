// The compositor on a host's AF_UNIX socket (wayland_posix.h): file descriptors are its files, a
// pipe wakes its thread when the display queues events, poll(2) waits for what wayland.h watches.
#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "wayland_posix.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

enum { WATCH_MAX = 64, FILES_PER_MESSAGE = 16 };

struct WaylandSocket {
    WaylandCompositor *comp;
    char socket_path[256];
    int listen_fd;
    int wake_pipe[2];
    volatile int stop;
    pthread_mutex_t lock;
};

static int64_t failed(void) { return errno == EAGAIN || errno == EWOULDBLOCK ? WAYLAND_IO_AGAIN : -1; }

static void set_cloexec(int fd) { fcntl(fd, F_SETFD, FD_CLOEXEC); }

static int64_t io_receive(void *ctx, int64_t conn, void *buffer, size_t length, int64_t *files, size_t capacity,
                          size_t *count) {
    (void)ctx;
    *count = 0;
    struct iovec iov = {.iov_base = buffer, .iov_len = length};
    char control[CMSG_SPACE(sizeof(int) * FILES_PER_MESSAGE)];
    struct msghdr header = {.msg_iov = &iov, .msg_iovlen = 1, .msg_control = control, .msg_controllen = sizeof(control)};
    ssize_t n;
    do { n = recvmsg((int)conn, &header, MSG_DONTWAIT); } while (n < 0 && errno == EINTR);
    if (n < 0) return failed();
    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&header); cm; cm = CMSG_NXTHDR(&header, cm)) {
        if (cm->cmsg_level != SOL_SOCKET || cm->cmsg_type != SCM_RIGHTS) continue;
        size_t fds = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        const unsigned char *data = CMSG_DATA(cm);
        for (size_t i = 0; i < fds; ++i) {
            int fd;
            memcpy(&fd, data + i * sizeof(int), sizeof(int));
            set_cloexec(fd);
            if (*count < capacity) files[(*count)++] = fd;
            else close(fd);
        }
    }
    return n;
}

static int64_t io_send(void *ctx, int64_t conn, const void *buffer, size_t length, const int64_t *files, size_t count) {
    (void)ctx;
    struct iovec iov = {.iov_base = (void *)buffer, .iov_len = length};
    union {
        struct cmsghdr header;
        char bytes[CMSG_SPACE(sizeof(int) * FILES_PER_MESSAGE)];
    } control;
    memset(&control, 0, sizeof(control));
    struct msghdr header = {.msg_iov = &iov, .msg_iovlen = 1};
    if (count > FILES_PER_MESSAGE) return -1;
    if (count) {
        header.msg_control = control.bytes;
        header.msg_controllen = CMSG_SPACE(sizeof(int) * count);
        struct cmsghdr *cm = CMSG_FIRSTHDR(&header);
        cm->cmsg_level = SOL_SOCKET;
        cm->cmsg_type = SCM_RIGHTS;
        cm->cmsg_len = CMSG_LEN(sizeof(int) * count);
        for (size_t i = 0; i < count; ++i) {
            int fd = (int)files[i];
            memcpy(CMSG_DATA(cm) + i * sizeof(int), &fd, sizeof(int));
        }
    }
    // The socket does not block (accept_clients): neither does a send.
    int flags = MSG_DONTWAIT;
#ifdef MSG_NOSIGNAL
    flags |= MSG_NOSIGNAL;
#endif
    ssize_t n;
    do { n = sendmsg((int)conn, &header, flags); } while (n < 0 && errno == EINTR);
    return n < 0 ? failed() : n;
}

static void io_close(void *ctx, int64_t file) {
    (void)ctx;
    if (file >= 0) close((int)file);
}

static const void *io_map(void *ctx, int64_t file, size_t size) {
    (void)ctx;
    void *view = mmap(NULL, size, PROT_READ, MAP_SHARED, (int)file, 0);
    return view == MAP_FAILED ? NULL : view;
}

static void io_unmap(void *ctx, const void *view, size_t size) {
    (void)ctx;
    if (view) munmap((void *)view, size);
}

static int64_t io_memory_file(void *ctx, const void *bytes, size_t size) {
    (void)ctx;
    char name[] = "/tmp/vmia-xkb.XXXXXX";
    int fd = mkstemp(name);
    if (fd < 0) return -1;
    unlink(name);
    set_cloexec(fd);
    if (write(fd, bytes, size) != (ssize_t)size) {
        close(fd);
        return -1;
    }
    return fd;
}

static int io_pipe(void *ctx, int64_t ends[2]) {
    (void)ctx;
    int fds[2];
    if (pipe(fds)) return -1;
    set_cloexec(fds[0]);
    set_cloexec(fds[1]);
    fcntl(fds[0], F_SETFL, O_NONBLOCK);
    ends[0] = fds[0];
    ends[1] = fds[1];
    return 0;
}

static int64_t io_read(void *ctx, int64_t file, void *buffer, size_t length) {
    (void)ctx;
    ssize_t n;
    do { n = read((int)file, buffer, length); } while (n < 0 && errno == EINTR);
    return n < 0 ? failed() : n;
}

static int64_t io_write(void *ctx, int64_t file, const void *buffer, size_t length) {
    (void)ctx;
    // A client's pipe, which waits as the client made it: a pipe that poll says has room takes PIPE_BUF.
    struct pollfd room = {.fd = (int)file, .events = POLLOUT};
    if (poll(&room, 1, 0) <= 0) return WAYLAND_IO_AGAIN;
    if (length > PIPE_BUF) length = PIPE_BUF;
    ssize_t n;
    do { n = write((int)file, buffer, length); } while (n < 0 && errno == EINTR);
    return n < 0 ? failed() : n;
}

static void io_lock(void *ctx) { pthread_mutex_lock(&((WaylandSocket *)ctx)->lock); }
static void io_unlock(void *ctx) { pthread_mutex_unlock(&((WaylandSocket *)ctx)->lock); }

// The wake pipe is non-blocking. A full pipe (EAGAIN) already holds an unread wake-up, which is all
// the compositor thread needs, so only EINTR is retried.
static void io_wake(void *ctx) {
    WaylandSocket *self = ctx;
    char b = 1;
    while (write(self->wake_pipe[1], &b, 1) < 0 && errno == EINTR) {}
}

WaylandSocket *wayland_socket_create(const char *socket_path, const HostDisplayHal *hal, const WaylandOptions *options) {
    if (!socket_path || !*socket_path || !hal) return NULL;
    WaylandSocket *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    self->listen_fd = -1;
    self->wake_pipe[0] = self->wake_pipe[1] = -1;
    snprintf(self->socket_path, sizeof(self->socket_path), "%s", socket_path);
    pthread_mutex_init(&self->lock, NULL);
    WaylandIo io = {
        .ctx = self, .receive = io_receive, .send = io_send, .close = io_close, .map = io_map, .unmap = io_unmap,
        .memory_file = io_memory_file, .pipe = io_pipe, .read = io_read, .write = io_write,
        .lock = io_lock, .unlock = io_unlock, .wake = io_wake,
    };

    if (pipe(self->wake_pipe) != 0) goto fail;
    for (int i = 0; i < 2; ++i) {
        set_cloexec(self->wake_pipe[i]);
        fcntl(self->wake_pipe[i], F_SETFL, O_NONBLOCK);
    }
    self->comp = wayland_compositor_new(hal, &io, options);
    if (!self->comp) goto fail;

    self->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (self->listen_fd < 0) goto fail;
    set_cloexec(self->listen_fd);
    fcntl(self->listen_fd, F_SETFL, O_NONBLOCK);
    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    size_t length = strlen(socket_path);
    if (length >= sizeof(addr.sun_path)) goto fail;
    memcpy(addr.sun_path, socket_path, length + 1);
    unlink(socket_path);
    if (bind(self->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) goto fail;
    chmod(socket_path, 0700);
    if (listen(self->listen_fd, 16) != 0) goto fail;
    return self;

fail:
    wayland_socket_destroy(self);
    return NULL;
}

WaylandCompositor *wayland_socket_compositor(WaylandSocket *self) { return self->comp; }

void wayland_socket_stop(WaylandSocket *self) {
    if (!self) return;
    self->stop = 1;
    if (self->wake_pipe[1] >= 0) io_wake(self);
}

static void accept_clients(WaylandSocket *self) {
    for (;;) {
        int fd = accept(self->listen_fd, NULL, NULL);
        if (fd < 0) break;
        set_cloexec(fd);
        fcntl(fd, F_SETFL, O_NONBLOCK);
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        wayland_compositor_add_client(self->comp, fd);
    }
}

void wayland_socket_run(WaylandSocket *self) {
    if (!self) return;
    int timeout_ms = wayland_compositor_dispatch(self->comp);
    while (!self->stop) {
        WaylandWatch watched[WATCH_MAX];
        size_t count = wayland_compositor_watched(self->comp, watched, WATCH_MAX);
        struct pollfd pfds[2 + WATCH_MAX];
        nfds_t nfds = 0;
        pfds[nfds++] = (struct pollfd){.fd = self->listen_fd, .events = POLLIN};
        pfds[nfds++] = (struct pollfd){.fd = self->wake_pipe[0], .events = POLLIN};
        for (size_t i = 0; i < count; ++i)
            pfds[nfds++] = (struct pollfd){.fd = (int)watched[i].file,
                                           .events = (short)(POLLIN | (watched[i].writing ? POLLOUT : 0))};
        int rc = poll(pfds, nfds, timeout_ms);
        if (rc < 0 && errno != EINTR) break;
        if (pfds[0].revents & POLLIN) accept_clients(self);
        if (pfds[1].revents & POLLIN) {
            char drain[64];
            while (read(self->wake_pipe[0], drain, sizeof(drain)) > 0) {}
        }
        timeout_ms = wayland_compositor_dispatch(self->comp);
    }
}

void wayland_socket_destroy(WaylandSocket *self) {
    if (!self) return;
    wayland_compositor_free(self->comp);
    if (self->listen_fd >= 0) close(self->listen_fd);
    if (self->socket_path[0]) unlink(self->socket_path);
    if (self->wake_pipe[0] >= 0) close(self->wake_pipe[0]);
    if (self->wake_pipe[1] >= 0) close(self->wake_pipe[1]);
    pthread_mutex_destroy(&self->lock);
    free(self);
}
