// The guest's standard streams on the WebAssembly host (host/wasm/guest_stdio.h).

#include "host/nommu/guest_stdio.h"
#include "core/event/pipe.h"
#include "core/linux_errno.h"
#include "core/tty/pty.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef struct {
    GuestFileDescription *inner;
    uint32_t stream; // 0 = stdin, 1 = stdout, 2 = stderr
} WasmStreamEnd;

static const GuestFdResource *inner_res(void *meta) {
    return guest_file_resource(((WasmStreamEnd *)meta)->inner);
}

static int64_t stream_read(void *meta, void *buf, size_t len, unsigned flags) {
    const GuestFdResource *r = inner_res(meta);
    return r->ops->read ? r->ops->read(r->metadata, buf, len, flags) : -LINUX_EBADF;
}
static int64_t stream_write(void *meta, const void *buf, size_t len, unsigned flags) {
    const GuestFdResource *r = inner_res(meta);
    return r->ops->write ? r->ops->write(r->metadata, buf, len, flags) : -LINUX_EBADF;
}
static int64_t stream_ioctl(void *meta, uint32_t req, void *arg) {
    const GuestFdResource *r = inner_res(meta);
    return r->ops->ioctl ? r->ops->ioctl(r->metadata, req, arg) : -LINUX_ENOTTY;
}
static uint32_t stream_poll_mask(void *meta) {
    const GuestFdResource *r = inner_res(meta);
    return r->ops->poll_mask ? r->ops->poll_mask(r->metadata) : 0;
}
static struct KernelWaiterQueue *stream_wait_queue(void *meta, int for_write) {
    const GuestFdResource *r = inner_res(meta);
    return r->ops->wait_queue ? r->ops->wait_queue(r->metadata, for_write) : NULL;
}
static int stream_stat(void *meta, KernelStat *st) {
    const GuestFdResource *r = inner_res(meta);
    return r->ops->stat ? r->ops->stat(r->metadata, st) : -LINUX_EBADF;
}
static int stream_get_flags(void *meta) {
    const GuestFdResource *r = inner_res(meta);
    return r->ops->get_flags ? r->ops->get_flags(r->metadata) : 0;
}
static int stream_set_flags(void *meta, unsigned flags) {
    const GuestFdResource *r = inner_res(meta);
    return r->ops->set_flags ? r->ops->set_flags(r->metadata, flags) : 0;
}
static void stream_close(void *meta) {
    WasmStreamEnd *end = meta;
    guest_file_release(end->inner);
    free(end);
}
static int stream_snapshot(void *meta, KernelSnapshotFileOut *out) {
    WasmStreamEnd *end = meta;
    int flags = stream_get_flags(meta);
    kernel_snapshot_put_host_stream(out, &(KernelSnapshotHostStream){end->stream, (uint32_t)(flags >= 0 ? flags : 0)});
    return 0;
}

static const KernelFileOps wasm_stream_ops = {
    .scope = KSCOPE_PROCESS,
    .read = stream_read,
    .write = stream_write,
    .ioctl = stream_ioctl,
    .poll_mask = stream_poll_mask,
    .wait_queue = stream_wait_queue,
    .stat = stream_stat,
    .get_flags = stream_get_flags,
    .set_flags = stream_set_flags,
    .close = stream_close,
    .snapshot = stream_snapshot,
};

static int make_stream_pipe(uint32_t stream, GuestFileDescription **host_end, GuestFdResource *guest_out) {
    int guest_reads = (stream == 0);
    GuestFdTable ends;
    guest_fd_table_init(&ends);
    int fds[2];
    int error = kernel_pipe_create(&ends, 0, fds);
    if (error) return error;
    int guest = guest_reads ? fds[0] : fds[1], own = guest_reads ? fds[1] : fds[0];
    *host_end = guest_fd_acquire(&ends, own);
    GuestFileDescription *inner = guest_fd_acquire(&ends, guest);
    guest_fd_table_close_all(&ends);
    if (!*host_end || !inner) {
        if (*host_end) guest_file_release(*host_end);
        if (inner) guest_file_release(inner);
        *host_end = NULL;
        return -LINUX_ENOMEM;
    }
    const GuestFdResource *resource = guest_file_resource(*host_end);
    if (resource->ops->set_flags)
        resource->ops->set_flags(resource->metadata, (guest_reads ? KOPEN_WRONLY : KOPEN_RDONLY) | KOPEN_NONBLOCK);

    WasmStreamEnd *end = malloc(sizeof(*end));
    if (!end) {
        guest_file_release(*host_end);
        guest_file_release(inner);
        *host_end = NULL;
        return -LINUX_ENOMEM;
    }
    end->inner = inner;
    end->stream = stream;
    *guest_out = (GuestFdResource){.ops = &wasm_stream_ops, .metadata = end};
    return 0;
}

// One pipe: its guest end at descriptor `fd` of `table` and the host's end, nonblocking, in *host.
static int open_pipe(GuestFdTable *table, int fd, GuestFileDescription **host) {
    GuestFdResource res;
    int error = make_stream_pipe((uint32_t)fd, host, &res);
    if (error) return error;
    error = guest_fd_install(table, fd, res, 0);
    if (error < 0) {
        stream_close(res.metadata);
        return error;
    }
    return 0;
}

int wasm_stdio_restore_stream(WasmStdio *stdio, uint32_t stream, uint32_t flags, GuestFdResource *out) {
    (void)flags;
    if (stream > 2) return -LINUX_EINVAL;
    if (stdio->guest_inner[stream]) {
        WasmStreamEnd *end = malloc(sizeof(*end));
        if (!end) return -LINUX_ENOMEM;
        end->inner = guest_file_retain(stdio->guest_inner[stream]);
        end->stream = stream;
        *out = (GuestFdResource){.ops = &wasm_stream_ops, .metadata = end};
        return 0;
    }
    GuestFileDescription **slot = stream == 0 ? &stdio->input : &stdio->output[stream - 1];
    if (*slot) {
        guest_file_release(*slot);
        *slot = NULL;
    }
    int err = make_stream_pipe(stream, slot, out);
    if (!err) {
        WasmStreamEnd *end = out->metadata;
        stdio->guest_inner[stream] = guest_file_retain(end->inner);
    }
    return err;
}

int wasm_stdio_open(WasmStdio *stdio, GuestFdTable *table) {
    *stdio = (WasmStdio){0};
    int error = open_pipe(table, 0, &stdio->input);
    if (!error) error = open_pipe(table, 1, &stdio->output[0]);
    if (!error) error = open_pipe(table, 2, &stdio->output[1]);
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

int wasm_stdio_attached(WasmStdio *stdio, unsigned cols, unsigned rows) {
    return stdio->console ? kernel_pty_console_attached(guest_file_resource(stdio->console), cols, rows) : -LINUX_ENOTTY;
}

static int write_all(int fd, const char *data, size_t size) {
#if defined(__wasm__)
    while (size) {
        ssize_t written = write(fd, data, size);
        if (written <= 0) return -1;
        data += written, size -= (size_t)written;
    }
    return 0;
#else
    FILE *out = fd == 2 ? stderr : stdout;
    for (size_t i = 0; i < size; ++i) fputc((unsigned char)data[i], out);
    fflush(out);
    return 0;
#endif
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
            if (stdio->on_output) stdio->on_output(stdio->on_output_ctx, 1 + stream, buffer, (size_t)count);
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
    for (int stream = 0; stream < 3; ++stream)
        if (stdio->guest_inner[stream]) guest_file_release(stdio->guest_inner[stream]);
    if (stdio->console) guest_file_release(stdio->console);
    *stdio = (WasmStdio){0};
}
