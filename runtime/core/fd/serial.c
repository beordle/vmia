#include "core/fd/serial.h"

#include <stdio.h>
#include <string.h>

enum { PORTS_PER_CLASS = KERNEL_SERIAL_PORTS / 2, SERIAL_INODE = 0x10000 };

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
