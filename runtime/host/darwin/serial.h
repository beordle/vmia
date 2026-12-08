#ifndef ELF_RUNTIME_DARWIN_SERIAL_H
#define ELF_RUNTIME_DARWIN_SERIAL_H

#include "host/posix/serial.h"

// The supervisor's serial ports (host/posix/serial.h): IOKit's callout devices, which it knows by
// their registry entry (HostSerialPort.host_id), and pseudo-terminals named explicitly.
int darwin_serial_list(void);
int darwin_serial_authorize(HostSerialConfig *config, const char *host_path, const char *guest_path);
int darwin_serial_control(int fd, uint32_t request, int32_t input, int32_t *output);

#endif
