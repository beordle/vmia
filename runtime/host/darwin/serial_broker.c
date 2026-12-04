#include "serial.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

static int same_port(const DarwinSerialPort *port, const struct stat *info) {
    return S_ISCHR(info->st_mode) && info->st_rdev == port->identity.st_rdev &&
           info->st_dev == port->identity.st_dev && info->st_ino == port->identity.st_ino;
}

static int present(const DarwinSerialConfig *config, const DarwinSerialPort *port) {
    return !port->registry_id || config->present(port);
}

int darwin_serial_open(const DarwinSerialConfig *config, unsigned id, unsigned flags, int *out) {
    if (!config || !kernel_serial_has(config->ports, id)) return ENOENT;
    static const int access[] = {O_RDONLY, O_WRONLY, O_RDWR};
    unsigned mode = flags & KOPEN_ACCMODE;
    if (mode >= sizeof(access) / sizeof(access[0])) return EINVAL;
    const DarwinSerialPort *port = &config->entries[id - 1];
    if (!present(config, port)) return ENODEV;
    // The supervisor must not block waiting for carrier detect during open.
    int fd = open(port->path, access[mode] | O_NOCTTY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    if (fd < 0) return errno == ENOENT ? ENODEV : errno;
    struct stat info;
    int error = 0;
    if (fstat(fd, &info)) error = errno;
    else if (!same_port(port, &info) || !present(config, port)) error = ENODEV;
    else if (!isatty(fd)) error = ENOTTY;
    else if (!(flags & KOPEN_NONBLOCK) && fcntl(fd, F_SETFL, 0)) error = errno;
    if (error) close(fd);
    else *out = fd;
    return error;
}

unsigned darwin_serial_identify(const DarwinSerialConfig *config, int fd) {
    struct stat info;
    if (!config || !config->ports || fstat(fd, &info)) return 0;
    for (unsigned id = 1; id <= KERNEL_SERIAL_PORTS; ++id)
        if (kernel_serial_has(config->ports, id) && same_port(&config->entries[id - 1], &info)) return id;
    return 0;
}

int darwin_serial_control(int fd, uint32_t request, int32_t input, int32_t *output) {
    // Darwin and Linux use the same modem bit values, but different ioctl encodings.
    _Static_assert(TIOCM_LE == 1 && TIOCM_DTR == 2 && TIOCM_RTS == 4 && TIOCM_ST == 8 && TIOCM_SR == 16 &&
                   TIOCM_CTS == 32 && TIOCM_CAR == 64 && TIOCM_RNG == 128 && TIOCM_DSR == 256, "TTY modem bits");
    int bits = input;
    switch (request) {
    case KERNEL_TIOCMGET:
        if (ioctl(fd, TIOCMGET, &bits)) return errno;
        *output = bits;
        return 0;
    case KERNEL_TIOCMSET: return ioctl(fd, TIOCMSET, &bits) ? errno : 0;
    case KERNEL_TIOCMBIS: return ioctl(fd, TIOCMBIS, &bits) ? errno : 0;
    case KERNEL_TIOCMBIC: return ioctl(fd, TIOCMBIC, &bits) ? errno : 0;
    case KERNEL_TIOCSBRK: return ioctl(fd, TIOCSBRK) ? errno : 0;
    case KERNEL_TIOCCBRK: return ioctl(fd, TIOCCBRK) ? errno : 0;
    case KERNEL_TIOCEXCL: return ioctl(fd, TIOCEXCL) ? errno : 0;
    case KERNEL_TIOCNXCL: return ioctl(fd, TIOCNXCL) ? errno : 0;
    case KERNEL_TIOCOUTQ:
        if (ioctl(fd, TIOCOUTQ, &bits)) return errno;
        *output = bits;
        return 0;
    case KERNEL_TCFLSH: {
        static const int queues[] = {TCIFLUSH, TCOFLUSH, TCIOFLUSH};
        if (input < 0 || (unsigned)input >= sizeof(queues) / sizeof(queues[0])) return EINVAL;
        return tcflush(fd, queues[input]) ? errno : 0;
    }
    default: return ENOTTY;
    }
}
