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
#include "core/host_sync.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/net/unix_socket.h"
#include "core/snapshot/snapshot.h"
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
    KernelMutex events_lock; // around the host's events (WaylandIo.lock)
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
    // Its ends wait, as pipe(2)'s do: one goes to a client, which may not expect otherwise. `transfer` never does.
    int error = kernel_shared_pipe_create(self->service.instance, &self->files, KOPEN_CLOEXEC, cred->fsuid,
                                          cred->fsgid, fds);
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

// A host's window system may call from a thread of its own (macOS's main one). The runner looks for events by
// itself every few milliseconds: nothing wakes it.
static void io_lock(void *ctx) { kernel_mutex_lock(&((WaylandKernel *)ctx)->events_lock); }
static void io_unlock(void *ctx) { kernel_mutex_unlock(&((WaylandKernel *)ctx)->events_lock); }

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
    kernel_mutex_init(&self->events_lock);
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
        .pipe = io_pipe, .read = io_read, .write = io_write, .lock = io_lock, .unlock = io_unlock,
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
    kernel_mutex_destroy(&self->events_lock);
    free(self);
}

typedef struct {
    WaylandKernel *wk;
    const struct KernelFiles *files;
    struct KernelSnapshotObject **shared_objects;
} WkSnapCtx;

static int wk_save_conn(void *ctx, int64_t conn, SnapshotWriter *out) {
    WkSnapCtx *c = ctx;
    return kernel_unix_service_snapshot_save(&c->wk->service, (int)conn, out);
}

static int wk_save_file(void *ctx, int64_t file, SnapshotWriter *out) {
    WkSnapCtx *c = ctx;
    const GuestFdResource *res = file >= 0 ? guest_fd_get(&c->wk->files, (int)file) : NULL;
    char mount[KERNEL_TMPFS_MOUNT_NAME];
    uint64_t ino = 0;
    int64_t offset = 0;
    unsigned open_flags = 0;
    if (res && !kernel_tmpfs_file_identity(res, mount, sizeof(mount), &ino, &offset, &open_flags)) {
        snapshot_put_u8(out, 1);
        snapshot_put_string(out, mount);
        snapshot_put_u64(out, ino);
        snapshot_put_u64(out, (uint64_t)offset);
        snapshot_put_u32(out, open_flags);
    } else {
        snapshot_put_u8(out, 0);
    }
    return 0;
}

static int wk_restore_conn(void *ctx, SnapshotReader *in, int64_t *out_conn) {
    WkSnapCtx *c = ctx;
    int fd = -1;
    int err = kernel_unix_service_snapshot_restore(&c->wk->service, c->shared_objects, in, &fd);
    *out_conn = err ? -1 : (int64_t)fd;
    return err;
}

static int wk_restore_file(void *ctx, SnapshotReader *in, int64_t *out_file) {
    WkSnapCtx *c = ctx;
    *out_file = -1;
    uint8_t kind = snapshot_get_u8(in);
    if (in->error) return in->error;
    if (kind == 0) return 0;
    if (kind != 1) return -LINUX_EINVAL;
    char mount[KERNEL_TMPFS_MOUNT_NAME];
    snapshot_get_string(in, mount, sizeof(mount));
    uint64_t ino = snapshot_get_u64(in);
    int64_t offset = (int64_t)snapshot_get_u64(in);
    unsigned open_flags = snapshot_get_u32(in);
    if (in->error) return in->error;
    KernelTmpFs *fs = kernel_snapshot_tmpfs_named(c->files, mount);
    if (!fs) return -LINUX_ENODEV;
    GuestFdResource res = {0};
    int err = kernel_tmpfs_open_node(fs, ino, open_flags, offset, &res);
    if (err) return err;
    int fd = guest_fd_add(&c->wk->files, res, 0);
    if (fd < 0) {
        if (res.ops && res.ops->close) res.ops->close(res.metadata);
        return fd;
    }
    *out_file = (int64_t)fd;
    return 0;
}

int wayland_kernel_snapshot_save(WaylandKernel *self, SnapshotWriter *out) {
    if (!self || !self->comp || !out) return -LINUX_EINVAL;
    WkSnapCtx ctx = {.wk = self};
    WaylandSnapshotOps ops = {.ctx = &ctx, .save_conn = wk_save_conn, .save_file = wk_save_file};
    return wayland_compositor_snapshot_save(self->comp, out, &ops);
}

int wayland_kernel_snapshot_restore(WaylandKernel *self, const struct KernelFiles *files,
                                    struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    if (!self || !self->comp || !files || !in) return -LINUX_EINVAL;
    WkSnapCtx ctx = {.wk = self, .files = files, .shared_objects = shared_objects};
    WaylandSnapshotOps ops = {.ctx = &ctx, .restore_conn = wk_restore_conn, .restore_file = wk_restore_file};
    return wayland_compositor_snapshot_restore(self->comp, in, &ops);
}

static int wk_dev_save(void *ctx, SnapshotWriter *out) {
    return wayland_kernel_snapshot_save((WaylandKernel *)ctx, out);
}

static int wk_dev_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                          struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    if (format_version != 1) return -LINUX_ENOTSUP;
    return wayland_kernel_snapshot_restore((WaylandKernel *)ctx, files, shared_objects, in);
}

KernelSnapshotDevice wayland_kernel_snapshot_device(WaylandKernel *self, const char *instance_name) {
    return (KernelSnapshotDevice){
        .device_type = "display.wayland",
        .instance_name = instance_name && instance_name[0] ? instance_name : "wayland-0",
        .format_version = 1,
        .flags = SNAPSHOT_DEV_REQUIRED,
        .ctx = self,
        .save = wk_dev_save,
        .restore = wk_dev_restore,
    };
}
