#include "host/posix/pty_bridge.h"

#include "core/instance/control.h"
#include "core/linux_errno.h"
#include "core/tty/pty.h"

#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

typedef struct {
    GuestFileDescription *master;
    int host_in;
    int host_out;
    int resize_fd;
    struct termios saved_termios;
    int raw_in;
    pid_t owner_pid;
    _Atomic int stop;
    pthread_t thread;
    int started;
} PosixPtyBridge;

static PosixPtyBridge active_bridge = {.host_in = -1, .host_out = -1, .resize_fd = -1};

static void write_all_fd(int fd, const unsigned char *data, size_t size) {
    while (size > 0) {
        ssize_t n = write(fd, data, size);
        if (n > 0) {
            data += (size_t)n;
            size -= (size_t)n;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

static size_t drain_pty_output(PosixPtyBridge *b) {
    const GuestFdResource *r = guest_file_resource(b->master);
    if (!r || !r->ops || !r->ops->read) return 0;
    unsigned char buf[4096];
    size_t total = 0;
    for (;;) {
        int64_t n = r->ops->read(r->metadata, buf, sizeof(buf), KOPEN_NONBLOCK);
        if (n <= 0) break;
        if (b->host_out >= 0) write_all_fd(b->host_out, buf, (size_t)n);
        total += (size_t)n;
    }
    return total;
}

static int read_exact_fd(int fd, unsigned char *buf, size_t size) {
    size_t got = 0;
    while (got < size) {
        ssize_t n = read(fd, buf + got, size - got);
        if (n > 0) got += (size_t)n;
        else if (n < 0 && errno == EINTR) continue;
        else return -1;
    }
    return 0;
}

static void *bridge_thread(void *opaque) {
    PosixPtyBridge *b = opaque;
    const GuestFdResource *r = guest_file_resource(b->master);
    int in_fd = b->host_in;
    int rsz_fd = b->resize_fd;
    int poll_winsz = (rsz_fd < 0 && b->host_out >= 0 && isatty(b->host_out));
    unsigned short last_cols = 0, last_rows = 0;
    if (poll_winsz) {
        struct winsize ws;
        if (!ioctl(b->host_out, TIOCGWINSZ, &ws)) {
            last_cols = ws.ws_col;
            last_rows = ws.ws_row;
        }
    }
    unsigned winsz_ticks = 0;

    while (!atomic_load(&b->stop)) {
        size_t drained = drain_pty_output(b);
        if (r->ops->poll_mask && (r->ops->poll_mask(r->metadata) & GUEST_EVENT_HUP)) break;

        if (poll_winsz && ++winsz_ticks >= 12) {
            winsz_ticks = 0;
            struct winsize ws;
            if (!ioctl(b->host_out, TIOCGWINSZ, &ws) && ws.ws_col && ws.ws_row &&
                (ws.ws_col != last_cols || ws.ws_row != last_rows)) {
                last_cols = ws.ws_col;
                last_rows = ws.ws_row;
                (void)kernel_pty_resize(r, last_cols, last_rows);
            }
        }

        struct pollfd pfds[2] = {
            {in_fd, POLLIN, 0},
            {rsz_fd, POLLIN, 0},
        };
        int ready = poll(pfds, 2, drained ? 0 : 4);
        if (ready < 0) {
            if (errno == EINTR) continue;
            break;
        }
        if (in_fd >= 0 && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
            unsigned char buf[1024];
            ssize_t n = read(in_fd, buf, sizeof(buf));
            if (n > 0) {
                size_t off = 0;
                while (off < (size_t)n && !atomic_load(&b->stop)) {
                    int64_t w = r->ops->write(r->metadata, buf + off, (size_t)n - off, KOPEN_NONBLOCK);
                    if (w > 0) {
                        off += (size_t)w;
                    } else if (w == -LINUX_EAGAIN) {
                        drain_pty_output(b);
                        usleep(1000);
                    } else {
                        break;
                    }
                }
            } else if (n == 0 || (errno != EINTR && errno != EAGAIN)) {
                in_fd = -1;
            }
        }
        if (rsz_fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
            unsigned char hdr[CONTROL_HEADER_BYTES];
            unsigned char payload[4];
            if (read_exact_fd(rsz_fd, hdr, sizeof(hdr)) == 0 && hdr[0] == CONTROL_RESIZE &&
                read_exact_fd(rsz_fd, payload, sizeof(payload)) == 0) {
                uint16_t cols = 0, rows = 0;
                if (kernel_control_decode_resize(payload, sizeof(payload), &cols, &rows) == 0 && cols && rows)
                    (void)kernel_pty_resize(r, cols, rows);
            } else {
                rsz_fd = -1;
            }
        }
    }

    drain_pty_output(b);
    return NULL;
}

int posix_pty_bridge_attach(GuestFileDescription *master, int host_in, int host_out, int resize_fd) {
    if (!master) return -LINUX_EINVAL;
    active_bridge.master = master;
    active_bridge.host_in = host_in;
    active_bridge.host_out = host_out;
    active_bridge.resize_fd = resize_fd;
    active_bridge.raw_in = 0;
    if (host_in >= 0 && isatty(host_in) && !tcgetattr(host_in, &active_bridge.saved_termios)) {
        struct termios raw = active_bridge.saved_termios;
        cfmakeraw(&raw);
        active_bridge.raw_in = !tcsetattr(host_in, TCSANOW, &raw);
    }
    active_bridge.owner_pid = getpid();
    atomic_store(&active_bridge.stop, 0);
    active_bridge.started = 0;

    if (pthread_create(&active_bridge.thread, NULL, bridge_thread, &active_bridge) != 0) {
        if (active_bridge.raw_in) {
            tcsetattr(host_in, TCSANOW, &active_bridge.saved_termios);
            active_bridge.raw_in = 0;
        }
        guest_file_release(master);
        active_bridge.master = NULL;
        return -LINUX_EAGAIN;
    }
    active_bridge.started = 1;
    return 0;
}

int posix_pty_bridge_start(KernelTask *task, GuestFdTable *table, int host_in, int host_out, int resize_fd,
                           unsigned cols, unsigned rows) {
    GuestFileDescription *master = NULL;
    int err = kernel_pty_console(task, table, cols, rows, &master);
    if (err) return err;
    return posix_pty_bridge_attach(master, host_in, host_out, resize_fd);
}

void posix_pty_bridge_flush(void) {
    if (!active_bridge.started || active_bridge.owner_pid != getpid()) return;
    atomic_store(&active_bridge.stop, 1);
    pthread_join(active_bridge.thread, NULL);
    active_bridge.started = 0;
    if (active_bridge.raw_in && active_bridge.host_in >= 0) {
        tcsetattr(active_bridge.host_in, TCSANOW, &active_bridge.saved_termios);
        active_bridge.raw_in = 0;
    }
    if (active_bridge.master) {
        drain_pty_output(&active_bridge);
        guest_file_release(active_bridge.master);
        active_bridge.master = NULL;
    }
    if (active_bridge.host_in >= 0) close(active_bridge.host_in);
    if (active_bridge.host_out >= 0) close(active_bridge.host_out);
    if (active_bridge.resize_fd >= 0) close(active_bridge.resize_fd);
    active_bridge.host_in = active_bridge.host_out = active_bridge.resize_fd = -1;
}
