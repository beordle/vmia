#ifndef ELF_RUNTIME_DARWIN_SERIAL_H
#define ELF_RUNTIME_DARWIN_SERIAL_H

#include "core/fd/serial.h"

#include <sys/stat.h>

typedef struct {
    char path[256];
    struct stat identity;
    uint64_t registry_id; // zero for an explicitly attached pseudo-terminal
} DarwinSerialPort;

typedef struct {
    uint64_t ports;
    DarwinSerialPort entries[KERNEL_SERIAL_PORTS];
    int (*present)(const DarwinSerialPort *port);
} DarwinSerialConfig;

int darwin_serial_list(void);
int darwin_serial_authorize(DarwinSerialConfig *config, const char *host_path, const char *guest_path);
int darwin_serial_open(const DarwinSerialConfig *config, unsigned port, unsigned flags, int *out);
unsigned darwin_serial_identify(const DarwinSerialConfig *config, int fd);
int darwin_serial_control(int fd, uint32_t request, int32_t input, int32_t *output);

#endif
