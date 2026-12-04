#ifndef ELF_RUNTIME_WINDOWS_SERIAL_H
#define ELF_RUNTIME_WINDOWS_SERIAL_H

#include "core/event/waiter.h"
#include "core/fd/serial.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

typedef struct {
    uint64_t ports;
    struct {
        unsigned number;
        wchar_t target[256];
    } entries[KERNEL_SERIAL_PORTS];
} WindowsSerialConfig;

// Launcher-side authorization is immutable after workers are admitted.
DWORD windows_serial_authorize(WindowsSerialConfig *config, const wchar_t *name, const wchar_t *guest);
int windows_serial_open(const WindowsSerialConfig *config, unsigned port, HANDLE *out);

int windows_serial_devices(KernelSerialDevices *out, const KernelBlockHooks *block);
int windows_serial_status(HANDLE handle, COMSTAT *status);
uint32_t windows_serial_ready(HANDLE handle);
int windows_serial_ioctl(HANDLE handle, uint32_t request, void *argument);

#endif
