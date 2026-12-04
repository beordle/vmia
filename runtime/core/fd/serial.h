#ifndef ELF_RUNTIME_CORE_SERIAL_H
#define ELF_RUNTIME_CORE_SERIAL_H

#include "core/fs/fs.h"

// The Linux TTY ABI shared by the host adapters.
typedef struct {
    uint32_t input, output, control, local;
    uint8_t line, characters[19];
} LinuxTermios;

enum { KERNEL_SERIAL_PORTS = 64, KERNEL_SERIAL_NAME = 12 };

// An instance publishes guest device names independently of host handles.
// Each successful open returns a fresh file resource for the usual FD table.
typedef struct {
    uint64_t ports;
    int (*open)(const void *context, unsigned port, uint64_t flags, GuestFdResource *out);
    const void *context;
} KernelSerialDevices;

// Names are relative to /dev. Port zero is invalid. The broker uses these same IDs.
unsigned kernel_serial_port(const char *name);
void kernel_serial_name(unsigned port, char name[KERNEL_SERIAL_NAME]);
void kernel_serial_stat(unsigned port, KernelStat *out);
uint32_t kernel_serial_baud_code(uint32_t rate);
uint32_t kernel_serial_baud_rate(uint32_t code);

static inline int kernel_serial_has(uint64_t ports, unsigned port) {
    return port && port <= KERNEL_SERIAL_PORTS && (ports & (UINT64_C(1) << (port - 1))) != 0;
}

#endif
