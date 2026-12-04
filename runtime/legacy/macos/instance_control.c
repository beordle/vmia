#include "instance_control.h"
#include "ipc.h"
#include "rootfs.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

int instance_control_socket(const char *path, int server) {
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

int instance_open_export_item(const char *control, const char *guest_path) {
    if (!guest_path || guest_path[0] != '/') {
        errno = EINVAL;
        return -1;
    }
    size_t length = strnlen(guest_path, ROOTFS_PATH_MAX);
    if (length == ROOTFS_PATH_MAX) {
        errno = ENAMETOOLONG;
        return -1;
    }
    int fd = instance_control_socket(control, 0);
    if (fd < 0) return -1;
    struct {
        InstanceRequest header;
        char path[ROOTFS_PATH_MAX];
    } request = {.header = {INSTANCE_REQUEST_MAGIC, INSTANCE_OPEN_EXPORT, 0}};
    memcpy(request.path, guest_path, length + 1);
    InstanceReply reply = {0};
    int file = -1;
    int result = ipc_call(fd, &request, sizeof(request.header) + length + 1, -1, &reply, sizeof(reply), &file);
    int error = result ? errno : reply.error;
    close(fd);
    if (error || file < 0) {
        if (file >= 0) close(file);
        errno = error ? error : EIO;
        return -1;
    }
    return file;
}
