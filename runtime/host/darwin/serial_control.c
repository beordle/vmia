#include "serial.h"

#include <errno.h>
#include <fcntl.h>
#include <sys/ioctl.h>
#include <termios.h>
#include <unistd.h>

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
