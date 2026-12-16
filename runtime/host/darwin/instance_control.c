#include "instance_control.h"
#include "../posix/ipc.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/un.h>
#include <unistd.h>

int darwin_instance_control_socket(const char *path, int server) {
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    size_t length = strlen(path) + 1;
    if (length == 1 || length > sizeof(address.sun_path)) {
        errno = length == 1 ? EINVAL : ENAMETOOLONG;
        return -1;
    }
    memcpy(address.sun_path, path, length);
    address.sun_len = (unsigned char)(offsetof(struct sockaddr_un, sun_path) + length);
    int fd = socket(AF_UNIX, SOCK_DGRAM, 0);
    if (fd < 0) return -1;
    int result = fcntl(fd, F_SETFD, FD_CLOEXEC);
    if (!result && server) {
        mode_t previous = umask(077);
        result = bind(fd, (struct sockaddr *)&address, address.sun_len);
        int error = errno;
        umask(previous);
        errno = error;
    } else if (!result) {
        result = connect(fd, (struct sockaddr *)&address, address.sun_len);
    }
    if (!result) return fd;
    int error = errno;
    close(fd);
    errno = error;
    return -1;
}

int darwin_instance_pointer(int control, uint32_t x, uint32_t y, uint32_t buttons) {
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) return errno;
    const DarwinInstancePointerRequest request = {
        .request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_POINTER, 0},
        .x = x, .y = y, .buttons = buttons,
    };
    int error = ipc_send(control, &request, sizeof(request), &peer[1], 1, MSG_DONTWAIT) ? errno : 0;
    close(peer[1]);
    close(peer[0]);
    return error;
}

int darwin_instance_keyboard(int control, uint64_t report) {
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) return errno;
    const DarwinInstanceKeyboardRequest request = {
        .request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_KEYBOARD, 0},
        .report = report,
    };
    int error = ipc_send(control, &request, sizeof(request), &peer[1], 1, MSG_DONTWAIT) ? errno : 0;
    close(peer[1]);
    close(peer[0]);
    return error;
}

int darwin_instance_hid_event(int control, uint32_t kind, uint32_t flags, int32_t x, int32_t y, int32_t z) {
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) return errno;
    const DarwinInstanceHidEventRequest request = {
        .request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_HID_EVENT, 0},
        .kind = kind, .flags = flags, .x = x, .y = y, .z = z, .reserved = 0,
    };
    int error = ipc_send(control, &request, sizeof(request), &peer[1], 1, MSG_DONTWAIT) ? errno : 0;
    close(peer[1]);
    close(peer[0]);
    return error;
}

static int write_all_fd(int fd, const void *buf, size_t len) {
    const uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = write(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

static int read_all_fd(int fd, void *buf, size_t len) {
    uint8_t *p = buf;
    while (len > 0) {
        ssize_t n = read(fd, p, len);
        if (n < 0) {
            if (errno == EINTR) continue;
            return errno;
        }
        if (n == 0) return ECONNRESET;
        p += (size_t)n;
        len -= (size_t)n;
    }
    return 0;
}

int darwin_instance_clipboard_set(int control, const char *utf8, size_t len) {
    if (len > 4096) len = 4096;
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) return errno;
    const DarwinInstanceClipboardSetRequest request = {
        .request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_CLIPBOARD_SET, 0},
        .length = (uint32_t)len,
    };
    int error = 0;
    if (len && utf8) error = write_all_fd(peer[0], utf8, len);
    if (!error && ipc_send(control, &request, sizeof(request), &peer[1], 1, MSG_DONTWAIT)) error = errno;
    close(peer[1]);
    if (!error) {
        char ack;
        (void)read(peer[0], &ack, 1);
    }
    close(peer[0]);
    return error;
}

int darwin_instance_clipboard_get(int control, uint64_t previous, uint64_t *serial, uint32_t *origin,
                                  char *buf, size_t cap, size_t *out_len) {
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) return errno;
    const DarwinInstanceClipboardGetRequest request = {
        .request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_CLIPBOARD_GET, 0},
        .previous = previous,
    };
    int error = ipc_send(control, &request, sizeof(request), &peer[1], 1, MSG_DONTWAIT) ? errno : 0;
    close(peer[1]);
    if (!error) {
        DarwinInstanceClipboardReply reply = {0};
        error = read_all_fd(peer[0], &reply, sizeof(reply));
        if (!error) error = reply.error;
        if (!error) {
            size_t to_read = reply.length;
            if (to_read > cap) to_read = cap;
            if (to_read && buf) error = read_all_fd(peer[0], buf, to_read);
            if (!error) {
                if (serial) *serial = reply.serial;
                if (origin) *origin = reply.origin;
                if (out_len) *out_len = to_read;
            }
        }
    }
    close(peer[0]);
    return error;
}

int darwin_instance_open_url_get(int control, uint64_t previous, uint64_t *serial,
                                 char *buf, size_t cap, size_t *out_len) {
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) return errno;
    const DarwinInstanceOpenUrlRequest request = {
        .request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_OPEN_URL_GET, 0},
        .previous = previous,
    };
    int error = ipc_send(control, &request, sizeof(request), &peer[1], 1, MSG_DONTWAIT) ? errno : 0;
    close(peer[1]);
    if (!error) {
        DarwinInstanceOpenUrlReply reply = {0};
        error = read_all_fd(peer[0], &reply, sizeof(reply));
        if (!error) error = reply.error;
        if (!error) {
            size_t to_read = reply.length;
            if (to_read > cap) to_read = cap;
            if (to_read && buf) error = read_all_fd(peer[0], buf, to_read);
            if (!error) {
                if (serial) *serial = reply.serial;
                if (out_len) *out_len = to_read;
            }
        }
    }
    close(peer[0]);
    return error;
}

int darwin_instance_display_resize(int control, uint32_t width, uint32_t height, uint32_t scale) {
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) return errno;
    const DarwinInstanceResizeRequest request = {
        .request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_DISPLAY_RESIZE, 0},
        .width = width, .height = height, .scale = scale,
    };
    int error = ipc_send(control, &request, sizeof(request), &peer[1], 1, MSG_DONTWAIT) ? errno : 0;
    close(peer[1]);
    close(peer[0]);
    return error;
}

int darwin_instance_display_frame(int control, uint64_t previous, DarwinInstanceFrame *frame, int *file) {
    *file = -1;
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) return errno;
    const struct timeval deadline = {.tv_usec = 250000};
    const DarwinInstanceFrameRequest request = {
        .request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_DISPLAY_FRAME, 0}, .previous = previous,
    };
    int error = 0;
    if (setsockopt(peer[0], SOL_SOCKET, SO_RCVTIMEO, &deadline, sizeof(deadline)) ||
        ipc_send(control, &request, sizeof(request), &peer[1], 1, MSG_DONTWAIT)) error = errno;
    close(peer[1]);
    if (!error) {
        size_t count;
        ssize_t bytes = ipc_receive(peer[0], frame, sizeof(*frame), file, 1, &count, MSG_WAITALL);
        if (bytes < 0) error = errno;
        else if (!bytes) error = EPIPE;
        else if (bytes != (ssize_t)sizeof(*frame) || count != (size_t)(frame->error == 0)) error = EPROTO;
        else error = frame->error;
    }
    close(peer[0]);
    if (error && *file >= 0) {
        close(*file);
        *file = -1;
    }
    return error;
}

int darwin_instance_snapshot(const char *control, int out_fd, uint32_t options, DarwinInstanceSnapshotReply *reply) {
    memset(reply, 0, sizeof(*reply));
    int fd = darwin_instance_control_socket(control, 0);
    if (fd < 0) return errno;
    int peer[2];
    if (socketpair(AF_UNIX, SOCK_STREAM, 0, peer)) {
        int err = errno;
        close(fd);
        return err;
    }
    const DarwinInstanceRequest request = {DARWIN_INSTANCE_MAGIC, DARWIN_INSTANCE_SNAPSHOT, options};
    int files[2] = {peer[1], out_fd};
    int error = ipc_send(fd, &request, sizeof(request), files, 2, 0) ? errno : 0;
    close(fd);
    close(peer[1]);
    if (!error) error = read_all_fd(peer[0], reply, sizeof(*reply));
    close(peer[0]);
    if (!error && reply->error) error = reply->error;
    return error;
}
