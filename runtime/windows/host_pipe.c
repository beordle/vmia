#include "host_pipe.h"
#include "host_file.h"
#include "../core/errno_map.h"
#include "../core/fd_events.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>

enum { PIPE_BUFFER_BYTES = 64 * 1024, NAME_ATTEMPTS = 8 };

// A single-instance byte pipe named \\.\pipe\LOCAL\elfrun-<pid>-<n> (LOCAL: usable inside an
// AppContainer), both ends overlapped and not inheritable.
static int host_pipe(HANDLE *read_end, HANDLE *write_end) {
    static volatile LONG counter;
    for (int attempt = 0; attempt < NAME_ATTEMPTS; ++attempt) {
        wchar_t name[64];
        _snwprintf(name, sizeof(name) / sizeof(*name), L"\\\\.\\pipe\\LOCAL\\elfrun-%lu-%ld",
                   GetCurrentProcessId(), InterlockedIncrement(&counter));
        name[sizeof(name) / sizeof(*name) - 1] = 0;
        HANDLE server = CreateNamedPipeW(name,
                                         PIPE_ACCESS_INBOUND | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                                         PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                                         1, PIPE_BUFFER_BYTES, PIPE_BUFFER_BYTES, 0, NULL);
        if (server == INVALID_HANDLE_VALUE) {
            // A name another process with this pid left behind: take the next one.
            if (GetLastError() == ERROR_ACCESS_DENIED || GetLastError() == ERROR_PIPE_BUSY) continue;
            return -LINUX_ENFILE;
        }
        HANDLE client = CreateFileW(name, GENERIC_WRITE, 0, NULL, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, NULL);
        if (client == INVALID_HANDLE_VALUE) {
            CloseHandle(server);
            return -LINUX_ENFILE;
        }
        *read_end = server;
        *write_end = client;
        return 0;
    }
    return -LINUX_ENFILE;
}

int windows_pipe_create(GuestFdTable *files, uint64_t flags, const KernelBlockHooks *block, int fds[2]) {
    if (flags & ~(uint64_t)(KOPEN_NONBLOCK | KOPEN_CLOEXEC)) return -LINUX_EINVAL;
    HANDLE read_end, write_end;
    int err = host_pipe(&read_end, &write_end);
    if (err) return err;
    uint64_t nonblocking = flags & KOPEN_NONBLOCK;
    unsigned fd_flags = flags & KOPEN_CLOEXEC ? GUEST_FD_CLOEXEC : 0;
    GuestFdResource reader, writer;
    err = windows_file_open(read_end, KOPEN_RDONLY | nonblocking, WINDOWS_FILE_OVERLAPPED, NULL, block, &reader);
    if (err) {
        CloseHandle(write_end);
        return err;
    }
    err = windows_file_open(write_end, KOPEN_WRONLY | nonblocking, WINDOWS_FILE_OVERLAPPED, NULL, block, &writer);
    if (err) {
        guest_resource_close(reader);
        return err;
    }
    int read_fd = guest_fd_add(files, reader, fd_flags);
    if (read_fd < 0) {
        guest_resource_close(writer);
        return read_fd;
    }
    int write_fd = guest_fd_add(files, writer, fd_flags);
    if (write_fd < 0) {
        guest_fd_close(files, read_fd);
        return write_fd;
    }
    fds[0] = read_fd;
    fds[1] = write_fd;
    return 0;
}
