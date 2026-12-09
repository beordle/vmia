// The compositor on the instance's AF_UNIX sockets (wayland_kernel.h). Its files are descriptors of
// a table of its own; a client's wl_shm pool is a tmpfs file (a memfd) whose host memory object it
// views (core/host_memory.h), fetching what the client wrote through its own mapping before a frame
// is read where the two are not the same memory (the WebAssembly host).
#include "wayland_kernel.h"

#include "core/fd/fd_table.h"
#include "core/gpu/virtgpu.h"
#include "core/fs/tmpfs.h"
#include "core/event/shared_pipe.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/net/unix_socket.h"
#include "core/task/sys_cred.h"
#include "core/types.h"

#include <stdlib.h>
#include <string.h>

enum { FILES_PER_MESSAGE = 16, VIEW_SLOTS = 64 };

// A view of a file's memory object, by file: what fetch finds the object of a file by.
typedef struct {
    int64_t file;
    int64_t handle;
    uint64_t offset; // of the view in the object
    const void *view;
    size_t size;
} View;

struct WaylandKernel {
    WaylandCompositor *comp;
    KernelUnixService service;
    GuestFdTable files;
    int listener;
    int moved; // what the last dispatch moved
    View views[VIEW_SLOTS];
};

static int64_t again(int64_t result) { return result == -LINUX_EAGAIN ? WAYLAND_IO_AGAIN : result; }

static int64_t io_receive(void *ctx, int64_t conn, void *buffer, size_t length, int64_t *files, size_t capacity,
                          size_t *count) {
    WaylandKernel *self = ctx;
    int32_t fds[FILES_PER_MESSAGE];
    unsigned got = 0;
    int64_t result = kernel_unix_service_receive(&self->service, (int)conn, buffer, length, fds, FILES_PER_MESSAGE, &got);
    *count = 0;
    for (unsigned index = 0; index < got; ++index) {
        if (*count < capacity) files[(*count)++] = fds[index];
        else guest_fd_close(&self->files, fds[index]);
    }
    if (result > 0) self->moved = 1;
    return again(result);
}

static int64_t io_send(void *ctx, int64_t conn, const void *buffer, size_t length, const int64_t *files, size_t count) {
    WaylandKernel *self = ctx;
    if (count > FILES_PER_MESSAGE) return -1;
    int32_t fds[FILES_PER_MESSAGE];
    for (size_t index = 0; index < count; ++index) fds[index] = (int32_t)files[index];
    int64_t result = kernel_unix_service_send(&self->service, (int)conn, buffer, length, fds, (unsigned)count);
    if (result > 0) self->moved = 1;
    return again(result);
}

static void io_close(void *ctx, int64_t file) {
    WaylandKernel *self = ctx;
    if (file >= 0) guest_fd_close(&self->files, (int)file);
}

static View *view_of_file(WaylandKernel *self, int64_t file) {
    for (size_t index = 0; index < VIEW_SLOTS; ++index)
        if (self->views[index].view && self->views[index].file == file) return &self->views[index];
    return NULL;
}

static const void *io_map(void *ctx, int64_t file, size_t size) {
    WaylandKernel *self = ctx;
    View *slot = NULL;
    for (size_t index = 0; index < VIEW_SLOTS && !slot; ++index)
        if (!self->views[index].view) slot = &self->views[index];
    GuestFileDescription *description = slot ? guest_fd_acquire(&self->files, (int)file) : NULL;
    if (!description) return NULL;
    const GuestFdResource *resource = guest_file_resource(description);
    int64_t handle = -1;
    uint64_t capacity = 0, inode = 0, offset = 0;
    int error = resource->ops && resource->ops->memory_object
                    ? resource->ops->memory_object(resource->metadata, size, &offset, &handle, &capacity, &inode)
                    : -LINUX_ENODEV;
    // The handle is the open file's, valid while it is: the pool keeps the file open as long as
    // the view.
    guest_file_release(description);
    // The pool's bytes from `offset` of the object on (0 for a memfd, the pool every client sends).
    if (error || offset > capacity || size > capacity - offset) return NULL;
    unsigned char *mapped = host_memory_map(handle, offset + size);
    if (!mapped) return NULL;
    *slot = (View){.file = file, .handle = handle, .offset = offset, .view = mapped + offset, .size = size};
    return mapped + offset;
}

static void io_unmap(void *ctx, const void *view, size_t size) {
    WaylandKernel *self = ctx;
    for (size_t index = 0; index < VIEW_SLOTS; ++index)
        if (self->views[index].view == view) {
            const View *slot = &self->views[index];
            host_memory_unmap((unsigned char *)slot->view - slot->offset, slot->offset + size);
            self->views[index] = (View){0};
            return;
        }
}

static void io_fetch(void *ctx, int64_t file, size_t offset, size_t length) {
    View *view = view_of_file(ctx, file);
    if (view) host_memory_fetch(view->handle, view->offset + offset, length);
}

static uint32_t io_dmabuf_resource(void *ctx, int64_t file) {
    WaylandKernel *self = ctx;
    GuestFileDescription *description = guest_fd_acquire(&self->files, (int)file);
    if (!description) return 0;
    uint32_t res = kernel_gpu_dmabuf_resource(guest_file_resource(description));
    guest_file_release(description);
    return res;
}

static int64_t io_memory_file(void *ctx, const void *bytes, size_t size) {
    WaylandKernel *self = ctx;
    GuestFdResource resource;
    KernelObjectId id;
    int made = kernel_tmpfs_text_create(self->service.instance, bytes, size, KOPEN_RDONLY, 0, &resource, &id);
    if (made <= 0) return -1;
    int fd = guest_fd_add(&self->files, resource, GUEST_FD_CLOEXEC);
    return fd < 0 ? -1 : fd;
}

static int io_pipe(void *ctx, int64_t ends[2]) {
    WaylandKernel *self = ctx;
    const KernelCredentials *cred = kernel_cred_current();
    int fds[2];
    int error = kernel_shared_pipe_create(self->service.instance, &self->files, KOPEN_NONBLOCK | KOPEN_CLOEXEC,
                                          cred->fsuid, cred->fsgid, fds);
    if (error) return error;
    ends[0] = fds[0];
    ends[1] = fds[1];
    return 0;
}

static int64_t transfer(WaylandKernel *self, int64_t file, void *buffer, const void *data, size_t length) {
    GuestFileDescription *description = guest_fd_acquire(&self->files, (int)file);
    if (!description) return -1;
    const GuestFdResource *resource = guest_file_resource(description);
    int64_t result = -LINUX_EINVAL;
    if (buffer && resource->ops && resource->ops->read)
        result = resource->ops->read(resource->metadata, buffer, length, KOPEN_NONBLOCK);
    else if (data && resource->ops && resource->ops->write)
        result = resource->ops->write(resource->metadata, data, length, KOPEN_NONBLOCK);
    guest_file_release(description);
    if (result > 0) self->moved = 1;
    return again(result);
}

static int64_t io_read(void *ctx, int64_t file, void *buffer, size_t length) {
    return transfer(ctx, file, buffer, NULL, length);
}

static int64_t io_write(void *ctx, int64_t file, const void *buffer, size_t length) {
    return transfer(ctx, file, NULL, buffer, length);
}

WaylandKernel *wayland_kernel_create(struct Instance *instance, struct KernelFiles *names, const char *path,
                                     const HostDisplayHal *hal, const WaylandOptions *options, int *error) {
    *error = -LINUX_ENOMEM;
    if (!instance || !instance->unix_sockets) {
        *error = -LINUX_EAFNOSUPPORT;
        return NULL;
    }
    WaylandKernel *self = calloc(1, sizeof(*self));
    if (!self) return NULL;
    guest_fd_table_init(&self->files);
    self->service = (KernelUnixService){.instance = instance, .view = instance->unix_sockets, .files = &self->files};
    self->listener = -1;
    int64_t listener = kernel_unix_service_listen(&self->service, names, path);
    if (listener < 0) {
        *error = (int)listener;
        wayland_kernel_destroy(self);
        return NULL;
    }
    self->listener = (int)listener;
    WaylandIo io = {
        .ctx = self, .receive = io_receive, .send = io_send, .close = io_close, .map = io_map, .unmap = io_unmap,
        .fetch = io_fetch, .dmabuf_resource = io_dmabuf_resource, .memory_file = io_memory_file,
        .pipe = io_pipe, .read = io_read, .write = io_write,
    };
    self->comp = wayland_compositor_new(hal, &io, options);
    if (!self->comp) {
        wayland_kernel_destroy(self);
        return NULL;
    }
    *error = 0;
    return self;
}

WaylandCompositor *wayland_kernel_compositor(WaylandKernel *self) { return self->comp; }

int wayland_kernel_dispatch(WaylandKernel *self, int *moved) {
    self->moved = 0;
    for (;;) {
        int64_t conn = kernel_unix_service_accept(&self->service, self->listener);
        if (conn < 0) break;
        self->moved = 1;
        wayland_compositor_add_client(self->comp, conn);
    }
    int wait = wayland_compositor_dispatch(self->comp);
    *moved = self->moved;
    return wait;
}

void wayland_kernel_destroy(WaylandKernel *self) {
    if (!self) return;
    wayland_compositor_free(self->comp); // its clients, views and files
    guest_fd_table_close_all(&self->files);
    free(self);
}
