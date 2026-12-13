#ifndef ELF_RUNTIME_POSIX_SERIAL_H
#define ELF_RUNTIME_POSIX_SERIAL_H

// The host serial ports an instance may give its guest (`--serial HOST GUEST`), on a host whose
// ports are character devices: the guest's port number (core/fd/serial.h) for each, and how the
// host's device is told from another that takes its path later. Who holds the table is the
// host's: Linux's workers have it themselves, macOS's supervisor opens a port for its sandboxed
// worker (host/darwin/serial.h).

#include "core/fd/serial.h"

#include <sys/stat.h>

typedef struct {
    char path[256];
    struct stat identity;
    uint64_t host_id; // what the host's discovery knows the device by; 0: nothing beyond its node
} HostSerialPort;

typedef struct HostSerialConfig {
    uint64_t ports;
    HostSerialPort entries[KERNEL_SERIAL_PORTS];
    // Whether a port the host's discovery named (host_id) is still the device it was. NULL: none.
    int (*present)(const HostSerialPort *port);
    // The device is its number alone: Linux's devtmpfs makes a new node for an adapter plugged in
    // again, with the number it had. Otherwise the node itself (its file system and inode) too.
    int by_number;
} HostSerialConfig;

// Gives the guest port `guest_path` (/dev/ttyUSBn or /dev/ttyACMn) the host's character device at
// `host_path`, which the host has resolved. Returns 0 or a host errno: EINVAL for a guest path that
// names no serial port, EEXIST for a guest port or a host device already given, ENOTTY for no
// character device.
int host_serial_authorize(HostSerialConfig *config, const char *host_path, const char *guest_path, uint64_t host_id);

// Opens guest port `port` with the guest's KOPEN_* flags: the access mode and O_NONBLOCK, never as
// a controlling terminal, and without waiting for carrier. Returns 0 with the descriptor in *out,
// or a host errno: ENOENT for a port not given, ENODEV for a device that is gone.
int host_serial_open(const HostSerialConfig *config, unsigned port, unsigned flags, int *out);

// The guest port `fd` is, or 0.
unsigned host_serial_identify(const HostSerialConfig *config, int fd);

#endif
