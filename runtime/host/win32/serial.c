#include "serial.h"
#include "broker.h"
#include "host_file.h"
#include "worker_options.h"
#include "host/win32/errno_map.h"

#include <stdlib.h>
#include <string.h>
#include <wchar.h>

static int serial_error(DWORD error) {
    switch (error) {
    case ERROR_FILE_NOT_FOUND: case ERROR_PATH_NOT_FOUND: case ERROR_NOT_READY: case ERROR_DEVICE_NOT_CONNECTED:
        return -LINUX_ENODEV;
    case ERROR_SHARING_VIOLATION: return -LINUX_EBUSY;
    default: return -linux_errno_from_win32(error);
    }
}

static unsigned com_number(const wchar_t *name) {
    if (_wcsnicmp(name, L"COM", 3) || name[3] < L'1' || name[3] > L'9') return 0;
    unsigned number = 0;
    for (name += 3; *name; ++name) {
        if (*name < L'0' || *name > L'9') return 0;
        number = number * 10 + (unsigned)(*name - L'0');
        if (number > 65535) return 0;
    }
    return number;
}

DWORD windows_serial_authorize(WindowsSerialConfig *config, const wchar_t *name, const wchar_t *guest) {
    unsigned number = com_number(name);
    if (!number || wcsncmp(guest, L"/dev/", 5)) return ERROR_INVALID_PARAMETER;
    char *leaf = windows_utf8_from_wide(guest + 5);
    if (!leaf) return ERROR_INVALID_PARAMETER;
    unsigned port = kernel_serial_port(leaf);
    free(leaf);
    if (!port) return ERROR_INVALID_PARAMETER;
    if (kernel_serial_has(config->ports, port)) return ERROR_ALREADY_EXISTS;
    wchar_t targets[1024];
    if (!QueryDosDeviceW(name, targets, sizeof(targets) / sizeof(*targets))) {
        DWORD error = GetLastError();
#ifdef ELF_RUNTIME_ENGINE_TEST
        // Wine can open its configured COM alias even when it cannot enumerate that alias.
        if (error != ERROR_FILE_NOT_FOUND) return error;
        targets[0] = 0;
#else
        return error;
#endif
    }
    if (wcslen(targets) >= sizeof(config->entries[0].target) / sizeof(wchar_t)) return ERROR_BUFFER_OVERFLOW;
    for (unsigned i = 0; i < KERNEL_SERIAL_PORTS; ++i) {
        if (config->entries[i].number == number ||
            (*targets && !_wcsicmp(config->entries[i].target, targets))) return ERROR_ALREADY_EXISTS;
    }
    config->entries[port - 1].number = number;
    wcscpy(config->entries[port - 1].target, targets);
    config->ports |= UINT64_C(1) << (port - 1);
    return ERROR_SUCCESS;
}

static int same_target(const wchar_t *name, const wchar_t *target) {
    wchar_t current[1024];
    return !*target || (QueryDosDeviceW(name, current, sizeof(current) / sizeof(*current)) && !_wcsicmp(current, target));
}

// The broker opens a Win32 communications handle, validates it, and drops its copy after
// transfer. Windows serial drivers keep the port exclusive until the last duplicate closes.
int windows_serial_open(const WindowsSerialConfig *config, unsigned port, HANDLE *out) {
    if (!kernel_serial_has(config->ports, port)) return -LINUX_ENOENT;
    wchar_t path[20];
    swprintf(path, sizeof(path) / sizeof(*path), L"\\\\.\\COM%u", config->entries[port - 1].number);
    const wchar_t *target = config->entries[port - 1].target;
    if (!same_target(path + 4, target)) return -LINUX_ENODEV;
    HANDLE handle = CreateFileW(path, GENERIC_READ | GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
    if (handle == INVALID_HANDLE_VALUE) return serial_error(GetLastError());
    DCB state = {.DCBlength = sizeof(state)};
    // MAXDWORD/MAXDWORD waits for the first byte, or returns bytes already queued.
    COMMTIMEOUTS timeouts = {MAXDWORD, MAXDWORD, MAXDWORD - 1, 0, 0};
    int error = !same_target(path + 4, target) ? -LINUX_ENODEV :
                GetFileType(handle) != FILE_TYPE_CHAR || !GetCommState(handle, &state) ? -LINUX_ENOTTY :
                SetCommTimeouts(handle, &timeouts) ? 0 : serial_error(GetLastError());
    if (error) CloseHandle(handle);
    else *out = handle;
    return error;
}

static int open_file(const void *context, unsigned port, uint64_t flags, GuestFdResource *out) {
    if ((flags & KOPEN_ACCMODE) == KOPEN_ACCMODE) return -LINUX_EINVAL;
    HANDLE handle;
    int error = windows_broker_serial_open(port, &handle);
    if (error) return error;
    return windows_serial_file(handle, port, flags, context, out);
}

int windows_serial_devices(KernelSerialDevices *out, const KernelBlockHooks *block) {
    uint64_t ports;
    int error = windows_broker_serial_list(&ports);
    if (!error) *out = (KernelSerialDevices){.ports = ports, .open = open_file, .context = block};
    return error;
}

int windows_serial_status(HANDLE handle, COMSTAT *status) {
    DWORD errors;
    return ClearCommError(handle, &errors, status) ? 0 : serial_error(GetLastError());
}

uint32_t windows_serial_ready(HANDLE handle) {
    COMSTAT status;
    int error = windows_serial_status(handle, &status);
    if (error) return error == -LINUX_ENODEV ? GUEST_EVENT_HUP | GUEST_EVENT_ERR : GUEST_EVENT_ERR;
    return (status.cbInQue ? GUEST_EVENT_IN : 0) | (status.cbOutQue ? 0 : GUEST_EVENT_OUT);
}

// Linux termios encodings supported by the Windows byte stream (no host line discipline).
enum {
    TTY_IXON = 0x400, TTY_IXOFF = 0x1000, TTY_CSTOPB = 0x40, TTY_CREAD = 0x80,
    TTY_PARENB = 0x100, TTY_PARODD = 0x200, TTY_CLOCAL = 0x800, TTY_CRTSCTS = 0x80000000u,
    TTY_CMSPAR = 0x40000000u, TTY_CSIZE = 0x30, TTY_VTIME = 5, TTY_VMIN = 6, TTY_VSTART = 8, TTY_VSTOP = 9,
};

static int get_mode(HANDLE handle, LinuxTermios *mode) {
    DCB state = {.DCBlength = sizeof(state)};
    COMMTIMEOUTS timeouts;
    if (!GetCommState(handle, &state) || !GetCommTimeouts(handle, &timeouts)) return serial_error(GetLastError());
    unsigned width = state.ByteSize >= 5 && state.ByteSize <= 8 ? state.ByteSize - 5 : 3;
    *mode = (LinuxTermios){.control = TTY_CREAD | TTY_CLOCAL | (width << 4) | kernel_serial_baud_code(state.BaudRate)};
    if (state.StopBits != ONESTOPBIT) mode->control |= TTY_CSTOPB;
    if (state.Parity != NOPARITY) mode->control |= TTY_PARENB;
    if (state.Parity == ODDPARITY || state.Parity == MARKPARITY) mode->control |= TTY_PARODD;
    if (state.Parity == MARKPARITY || state.Parity == SPACEPARITY) mode->control |= TTY_CMSPAR;
    if (state.fOutxCtsFlow && state.fRtsControl == RTS_CONTROL_HANDSHAKE) mode->control |= TTY_CRTSCTS;
    if (state.fOutX) mode->input |= TTY_IXON;
    if (state.fInX) mode->input |= TTY_IXOFF;
    mode->characters[TTY_VMIN] = timeouts.ReadTotalTimeoutConstant != 0;
    mode->characters[TTY_VSTART] = (uint8_t)state.XonChar;
    mode->characters[TTY_VSTOP] = (uint8_t)state.XoffChar;
    return 0;
}

static int set_mode(HANDLE handle, const LinuxTermios *mode, uint32_t request) {
    uint32_t baud = kernel_serial_baud_rate(mode->control);
    uint32_t input_baud = kernel_serial_baud_rate(mode->control >> 16);
    if (mode->line || mode->local || mode->output || mode->input & ~(TTY_IXON | TTY_IXOFF) ||
        !baud || (input_baud && input_baud != baud) || mode->characters[TTY_VMIN] > 1 || mode->characters[TTY_VTIME])
        return -LINUX_EINVAL;
    DCB state = {.DCBlength = sizeof(state)};
    if (!GetCommState(handle, &state)) return serial_error(GetLastError());
    DCB previous = state;
    state.BaudRate = baud;
    state.ByteSize = 5 + ((mode->control & TTY_CSIZE) >> 4);
    state.StopBits = !(mode->control & TTY_CSTOPB) ? ONESTOPBIT : state.ByteSize == 5 ? ONE5STOPBITS : TWOSTOPBITS;
    state.fParity = (mode->control & TTY_PARENB) != 0;
    state.Parity = !state.fParity ? NOPARITY : mode->control & TTY_CMSPAR ?
                   (mode->control & TTY_PARODD ? MARKPARITY : SPACEPARITY) :
                   (mode->control & TTY_PARODD ? ODDPARITY : EVENPARITY);
    state.fBinary = TRUE;
    state.fNull = state.fErrorChar = state.fAbortOnError = FALSE;
    state.fOutxDsrFlow = state.fDsrSensitivity = FALSE;
    state.fOutxCtsFlow = (mode->control & TTY_CRTSCTS) != 0;
    state.fRtsControl = state.fOutxCtsFlow ? RTS_CONTROL_HANDSHAKE :
                        state.fRtsControl == RTS_CONTROL_HANDSHAKE ? RTS_CONTROL_ENABLE : state.fRtsControl;
    state.fInX = (mode->input & TTY_IXOFF) != 0;
    state.fOutX = (mode->input & TTY_IXON) != 0;
    state.XonChar = (char)mode->characters[TTY_VSTART];
    state.XoffChar = (char)mode->characters[TTY_VSTOP];
    if (!state.fInX && !state.fOutX && state.XonChar == state.XoffChar) {
        state.XonChar = 0x11;
        state.XoffChar = 0x13;
    }
    if (!SetCommState(handle, &state)) return serial_error(GetLastError());
    COMMTIMEOUTS timeouts = {MAXDWORD, 0, 0, 0, 0};
    if (mode->characters[TTY_VMIN]) {
        timeouts.ReadTotalTimeoutMultiplier = MAXDWORD;
        timeouts.ReadTotalTimeoutConstant = MAXDWORD - 1;
    }
    if (!SetCommTimeouts(handle, &timeouts)) {
        int error = serial_error(GetLastError());
        SetCommState(handle, &previous);
        return error;
    }
    if (request == KERNEL_TCSETSF && !PurgeComm(handle, PURGE_RXCLEAR)) return serial_error(GetLastError());
    return 0;
}

int windows_serial_ioctl(HANDLE handle, uint32_t request, void *argument) {
    COMSTAT status;
    DWORD modem;
    uint64_t scalar;
    int32_t value;
    int error;
    LinuxTermios mode;
    switch (request) {
    case KERNEL_TCGETS:
        error = get_mode(handle, &mode);
        if (!error) memcpy(argument, &mode, sizeof(mode));
        return error;
    case KERNEL_TCSETS: case KERNEL_TCSETSW: case KERNEL_TCSETSF:
        memcpy(&mode, argument, sizeof(mode));
        return set_mode(handle, &mode, request);
    case KERNEL_FIONREAD: case KERNEL_TIOCOUTQ:
        error = windows_serial_status(handle, &status);
        if (error) return error;
        modem = request == KERNEL_FIONREAD ? status.cbInQue : status.cbOutQue;
        value = modem > INT32_MAX ? INT32_MAX : (int32_t)modem;
        memcpy(argument, &value, sizeof(value));
        return 0;
    case KERNEL_TCFLSH: {
        static const DWORD queues[] = {PURGE_RXCLEAR, PURGE_TXCLEAR, PURGE_RXCLEAR | PURGE_TXCLEAR};
        memcpy(&scalar, argument, sizeof(scalar));
        if (scalar >= sizeof(queues) / sizeof(*queues)) return -LINUX_EINVAL;
        return PurgeComm(handle, queues[scalar]) ? 0 : serial_error(GetLastError());
    }
    case KERNEL_TIOCMGET:
        if (!GetCommModemStatus(handle, &modem)) return serial_error(GetLastError());
        value = ((modem & MS_CTS_ON) ? 0x20 : 0) | ((modem & MS_DSR_ON) ? 0x100 : 0) |
                ((modem & MS_RING_ON) ? 0x80 : 0) | ((modem & MS_RLSD_ON) ? 0x40 : 0);
        memcpy(argument, &value, sizeof(value));
        return 0;
    case KERNEL_TIOCMBIS: case KERNEL_TIOCMBIC: case KERNEL_TIOCMSET:
        memcpy(&value, argument, sizeof(value));
        if (request == KERNEL_TIOCMSET || (value & 2))
            if (!EscapeCommFunction(handle, request != KERNEL_TIOCMBIC && (value & 2) ? SETDTR : CLRDTR))
                return serial_error(GetLastError());
        if (request == KERNEL_TIOCMSET || (value & 4))
            if (!EscapeCommFunction(handle, request != KERNEL_TIOCMBIC && (value & 4) ? SETRTS : CLRRTS))
                return serial_error(GetLastError());
        return 0;
    case KERNEL_TIOCSBRK: case KERNEL_TIOCCBRK:
        return EscapeCommFunction(handle, request == KERNEL_TIOCSBRK ? SETBREAK : CLRBREAK) ? 0 :
               serial_error(GetLastError());
    case KERNEL_TIOCEXCL: return 0;
    default: return -LINUX_ENOTTY;
    }
}
