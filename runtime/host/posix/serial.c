#include "serial.h"

#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <unistd.h>

static int same_port(const HostSerialConfig *config, const HostSerialPort *port, const struct stat *info) {
    return S_ISCHR(info->st_mode) && info->st_rdev == port->identity.st_rdev &&
           (config->by_number || (info->st_dev == port->identity.st_dev && info->st_ino == port->identity.st_ino));
}

static int present(const HostSerialConfig *config, const HostSerialPort *port) {
    return !port->host_id || !config->present || config->present(port);
}

int host_serial_authorize(HostSerialConfig *config, const char *host_path, const char *guest_path, uint64_t host_id) {
    if (strncmp(guest_path, "/dev/", 5)) return EINVAL;
    unsigned port = kernel_serial_port(guest_path + 5);
    if (!port) return EINVAL;
    if (kernel_serial_has(config->ports, port)) return EEXIST;
    HostSerialPort entry = {.host_id = host_id};
    if (strlen(host_path) >= sizeof(entry.path)) return ENAMETOOLONG;
    if (lstat(host_path, &entry.identity)) return errno;
    if (!S_ISCHR(entry.identity.st_mode)) return ENOTTY;
    for (unsigned i = 0; i < KERNEL_SERIAL_PORTS; ++i)
        if (kernel_serial_has(config->ports, i + 1) && entry.identity.st_rdev == config->entries[i].identity.st_rdev)
            return EEXIST;
    strcpy(entry.path, host_path);
    config->entries[port - 1] = entry;
    config->ports |= UINT64_C(1) << (port - 1);
    return 0;
}

int host_serial_open(const HostSerialConfig *config, unsigned id, unsigned flags, int *out) {
    if (!config || !kernel_serial_has(config->ports, id)) return ENOENT;
    static const int access[] = {O_RDONLY, O_WRONLY, O_RDWR};
    unsigned mode = flags & KOPEN_ACCMODE;
    if (mode >= sizeof(access) / sizeof(access[0])) return EINVAL;
    const HostSerialPort *port = &config->entries[id - 1];
    if (!present(config, port)) return ENODEV;
    // Without O_NONBLOCK an open of a line without carrier would wait for one (no CLOCAL yet).
    int fd = open(port->path, access[mode] | O_NOCTTY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? ENODEV : errno;
    struct stat info;
    int error = 0;
    if (fstat(fd, &info)) error = errno;
    else if (!same_port(config, port, &info) || !present(config, port)) error = ENODEV;
    else if (!isatty(fd)) error = ENOTTY;
    else if (!(flags & KOPEN_NONBLOCK) && fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) & ~O_NONBLOCK)) error = errno;
    if (error) close(fd);
    else *out = fd;
    return error;
}

unsigned host_serial_identify(const HostSerialConfig *config, int fd) {
    struct stat info;
    if (!config || !config->ports || fstat(fd, &info)) return 0;
    for (unsigned id = 1; id <= KERNEL_SERIAL_PORTS; ++id)
        if (kernel_serial_has(config->ports, id) && same_port(config, &config->entries[id - 1], &info)) return id;
    return 0;
}
