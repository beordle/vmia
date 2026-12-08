// The guest's standard streams on the WebAssembly host (host/wasm/guest_stdio.h).

#include "host/wasm/guest_stdio.h"
#include "core/event/pipe.h"
#include "core/linux_errno.h"
#include "core/tty/pty.h"

#include <string.h>
#include <unistd.h>

// One pipe: its guest end at descriptor `fd` of `table` and the host's end, nonblocking, in *host.
static int open_pipe(GuestFdTable *table, int fd, int guest_reads, GuestFileDescription **host) {
    GuestFdTable ends;
    guest_fd_table_init(&ends);
    int fds[2];
    int error = kernel_pipe_create(&ends, 0, fds);
    if (error) return error;
    int guest = guest_reads ? fds[0] : fds[1], own = guest_reads ? fds[1] : fds[0];
    *host = guest_fd_acquire(&ends, own);
    GuestFileDescription *guest_end = guest_fd_acquire(&ends, guest);
    guest_fd_table_close_all(&ends);
    if (!*host || !guest_end) return -LINUX_ENOMEM;
    const GuestFdResource *resource = guest_file_resource(*host);
    if (resource->ops->set_flags)
        resource->ops->set_flags(resource->metadata, (guest_reads ? KOPEN_WRONLY : KOPEN_RDONLY) | KOPEN_NONBLOCK);
    error = guest_fd_install_file(table, fd, guest_end, 0);
    return error < 0 ? error : 0;
}

int wasm_stdio_open(WasmStdio *stdio, GuestFdTable *table) {
    *stdio = (WasmStdio){0};
    int error = open_pipe(table, 0, 1, &stdio->input);
    if (!error) error = open_pipe(table, 1, 0, &stdio->output[0]);
    if (!error) error = open_pipe(table, 2, 0, &stdio->output[1]);
    return error;
}

int wasm_stdio_open_console(WasmStdio *stdio, struct KernelTask *task, GuestFdTable *table, unsigned cols,
                            unsigned rows) {
    *stdio = (WasmStdio){0};
    return kernel_pty_console(task, table, cols, rows, &stdio->console);
}

int wasm_stdio_resize(WasmStdio *stdio, unsigned cols, unsigned rows) {
    return stdio->console ? kernel_pty_resize(guest_file_resource(stdio->console), cols, rows) : -LINUX_ENOTTY;
}

static int write_all(int fd, const char *data, size_t size) {
    while (size) {
        ssize_t written = write(fd, data, size);
        if (written <= 0) return -1;
        data += written, size -= (size_t)written;
    }
    return 0;
}

int wasm_stdio_flush(WasmStdio *stdio) {
    int moved = 0;
    for (int stream = 0; stream < 2; ++stream) {
        GuestFileDescription *from = stdio->console ? (stream ? NULL : stdio->console) : stdio->output[stream];
        if (!from) continue;
        char buffer[4096];
        int64_t count;
        const GuestFdResource *file = guest_file_resource(from);
        while ((count = kernel_file_read(*file, buffer, sizeof(buffer), NULL)) > 0) {
            moved = 1;
            write_all(1 + stream, buffer, (size_t)count); // nowhere to tell a failure to: dropped
        }
    }
    return moved;
}

int64_t wasm_stdio_push(WasmStdio *stdio, const void *data, size_t size) {
    GuestFileDescription *to = stdio->console ? stdio->console : stdio->input;
    if (!to) return -LINUX_EPIPE;
    int64_t count = kernel_file_write(*guest_file_resource(to), data, size, NULL);
    return count == -LINUX_EAGAIN ? 0 : count;
}

void wasm_stdio_close_input(WasmStdio *stdio) {
    if (stdio->input) guest_file_release(stdio->input);
    stdio->input = NULL;
}

void wasm_stdio_close(WasmStdio *stdio) {
    wasm_stdio_flush(stdio);
    wasm_stdio_close_input(stdio);
    for (int stream = 0; stream < 2; ++stream)
        if (stdio->output[stream]) guest_file_release(stdio->output[stream]);
    if (stdio->console) guest_file_release(stdio->console);
    *stdio = (WasmStdio){0};
}
