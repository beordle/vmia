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
