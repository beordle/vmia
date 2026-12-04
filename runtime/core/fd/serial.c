#include "core/fd/serial.h"

#include <stdio.h>
#include <string.h>

enum { PORTS_PER_CLASS = KERNEL_SERIAL_PORTS / 2, SERIAL_INODE = 0x10000 };

static const uint32_t baud_rates[] = {
    0, 50, 75, 110, 134, 150, 200, 300, 600, 1200, 1800, 2400, 4800, 9600, 19200, 38400,
    0, 57600, 115200, 230400, 460800, 500000, 576000, 921600, 1000000,
    1152000, 1500000, 2000000, 2500000, 3000000, 3500000, 4000000,
};

uint32_t kernel_serial_baud_code(uint32_t rate) {
    for (unsigned i = 0; i < sizeof(baud_rates) / sizeof(*baud_rates); ++i)
        if (baud_rates[i] == rate) return i < 16 ? i : 0x1000 | (i - 16);
    return 15; // B38400 for a native rate outside the classic Linux termios ABI.
}

uint32_t kernel_serial_baud_rate(uint32_t code) {
    return baud_rates[(code & 0x1000 ? 16 : 0) + (code & 15)];
}

unsigned kernel_serial_port(const char *name) {
    unsigned offset;
    if (!strncmp(name, "ttyUSB", 6)) offset = 0;
    else if (!strncmp(name, "ttyACM", 6)) offset = PORTS_PER_CLASS;
    else return 0;
    const char *digits = name + 6;
    if (*digits < '0' || *digits > '9' || (*digits == '0' && digits[1])) return 0;
    unsigned minor = 0;
    for (; *digits >= '0' && *digits <= '9'; ++digits) {
        minor = minor * 10 + (unsigned)(*digits - '0');
        if (minor >= PORTS_PER_CLASS) return 0;
    }
    return *digits ? 0 : offset + minor + 1;
}

void kernel_serial_name(unsigned port, char name[KERNEL_SERIAL_NAME]) {
    unsigned index = port - 1;
    snprintf(name, KERNEL_SERIAL_NAME, "tty%s%u", index < PORTS_PER_CLASS ? "USB" : "ACM",
             index % PORTS_PER_CLASS);
}

void kernel_serial_stat(unsigned port, KernelStat *out) {
    unsigned index = port - 1;
    unsigned major = index < PORTS_PER_CLASS ? 188 : 166;
    unsigned minor = index % PORTS_PER_CLASS;
    *out = (KernelStat){.ino = SERIAL_INODE + port, .mode = 0020666, .nlink = 1, .blksize = 4096,
                        .rdev_major = major, .rdev_minor = minor, .rdev = (major << 8) | minor};
}
