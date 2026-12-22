// In-host X11 server on the instance's AF_UNIX sockets (x11_kernel.h).
#include "x11_kernel.h"

#include "core/fd/fd_table.h"
#include "core/fs/tmpfs.h"
#include "core/gpu/virtgpu.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/ipc/sysvipc.h"
#include "core/linux_errno.h"
#include "core/net/unix_socket.h"
#include "core/snapshot/snapshot.h"
#include "core/types.h"

#include <stdlib.h>
#include <string.h>

enum { X11_FILES_PER_MSG = 16, X11_VIEW_SLOTS = 256 };

typedef struct {
    int64_t file;
    int64_t handle;
    uint64_t offset;
    const void *view;
    size_t size;
} X11View;

struct X11Kernel {
    X11Server *srv;
    KernelUnixService service;
    GuestFdTable files;
    int listener;
    int moved;
    X11View views[X11_VIEW_SLOTS];
};

static int64_t x11_again(int64_t r) { return r == -LINUX_EAGAIN ? X11_IO_AGAIN : r; }

static int64_t io_receive(void *ctx, int64_t conn, void *buffer, size_t length, int64_t *files, size_t capacity,
                          size_t *count) {
    X11Kernel *self = ctx;
    int32_t fds[X11_FILES_PER_MSG];
    unsigned got = 0;
    int64_t r = kernel_unix_service_receive(&self->service, (int)conn, buffer, length, fds, X11_FILES_PER_MSG, &got);
    if (count) *count = 0;
    for (unsigned i = 0; i < got; ++i) {
        if (files && count && *count < capacity) files[(*count)++] = fds[i];
        else guest_fd_close(&self->files, fds[i]);
    }
    if (r > 0) self->moved = 1;
    return x11_again(r);
}

static int64_t io_send(void *ctx, int64_t conn, const void *buffer, size_t length) {
    X11Kernel *self = ctx;
    int64_t r = kernel_unix_service_send(&self->service, (int)conn, buffer, length, NULL, 0);
    if (r > 0) self->moved = 1;
    return x11_again(r);
}

static void io_close(void *ctx, int64_t file) {
    X11Kernel *self = ctx;
    if (file >= 0) guest_fd_close(&self->files, (int)file);
}

static X11View *view_of_file(X11Kernel *self, int64_t file) {
    for (size_t i = 0; i < X11_VIEW_SLOTS; ++i)
        if (self->views[i].view && self->views[i].file == file) return &self->views[i];
    return NULL;
}

static const void *io_map_fd(void *ctx, int64_t file, size_t size) {
    X11Kernel *self = ctx;
    X11View *slot = NULL;
    for (size_t i = 0; i < X11_VIEW_SLOTS && !slot; ++i)
        if (!self->views[i].view) slot = &self->views[i];
    GuestFileDescription *desc = slot ? guest_fd_acquire(&self->files, (int)file) : NULL;
    if (!desc) return NULL;
    const GuestFdResource *res = guest_file_resource(desc);
    int64_t handle = -1;
    uint64_t capacity = 0, inode = 0, offset = 0;
    int err = res->ops && res->ops->memory_object
                  ? res->ops->memory_object(res->metadata, size, &offset, &handle, &capacity, &inode)
                  : -LINUX_ENODEV;
    guest_file_release(desc);
    if (err || offset > capacity || size > capacity - offset) return NULL;
    unsigned char *mapped = host_memory_map(handle, offset + size);
    if (!mapped) return NULL;
    *slot = (X11View){.file = file, .handle = handle, .offset = offset, .view = mapped + offset, .size = size};
    return mapped + offset;
}

static void io_unmap_fd(void *ctx, const void *view, size_t size) {
    X11Kernel *self = ctx;
    for (size_t i = 0; i < X11_VIEW_SLOTS; ++i) {
        if (self->views[i].view == view) {
            const X11View *slot = &self->views[i];
            host_memory_unmap((unsigned char *)slot->view - slot->offset, slot->offset + size);
            self->views[i] = (X11View){0};
            return;
        }
    }
}

static void io_fetch_fd(void *ctx, int64_t file, size_t offset, size_t length) {
    X11View *v = view_of_file(ctx, file);
    if (v) host_memory_fetch(v->handle, v->offset + offset, length);
}

static int64_t io_open_sysv_shm(void *ctx, int32_t shmid, size_t *out_size) {
    X11Kernel *self = ctx;
    GuestFdResource res;
    size_t sz = 0;
    if (kernel_sysv_shm_open_resource(self->service.instance, shmid, 1, &res, &sz) != 0) return -1;
    int fd = guest_fd_add(&self->files, res, GUEST_FD_CLOEXEC);
    if (fd < 0) {
        guest_resource_close(res);
        return -1;
    }
    if (out_size) *out_size = sz;
    return fd;
}

static uint32_t io_dmabuf_resource(void *ctx, int64_t file) {
    X11Kernel *self = ctx;
    GuestFileDescription *description = guest_fd_acquire(&self->files, (int)file);
    if (!description) return 0;
    uint32_t res = kernel_gpu_dmabuf_resource(guest_file_resource(description));
    guest_file_release(description);
    return res;
}

static uint64_t io_time_ms(void *ctx) {
    (void)ctx;
    return (uint64_t)(kernel_clock_monotonic_ns() / 1000000);
}

X11Kernel *x11_kernel_create(struct Instance *instance, struct KernelFiles *names, const char *path,
                             const HostDisplayHal *hal, const X11Options *options, int *error) {
    if (error) *error = 0;
    if (!instance || !instance->unix_sockets) {
        if (error) *error = -LINUX_EAFNOSUPPORT;
        return NULL;
    }
    X11Kernel *self = calloc(1, sizeof(*self));
    if (!self) {
        if (error) *error = -LINUX_ENOMEM;
        return NULL;
    }
    self->listener = -1;
    guest_fd_table_init(&self->files);
    self->service = (KernelUnixService){.instance = instance, .view = instance->unix_sockets, .files = &self->files};
    int64_t fd = kernel_unix_service_listen(&self->service, names, path);
    if (fd < 0) {
        if (error) *error = (int)fd;
        guest_fd_table_close_all(&self->files);
        free(self);
        return NULL;
    }
    self->listener = (int)fd;
    X11Io io = {
        .ctx = self,
        .receive = io_receive,
        .send = io_send,
        .close = io_close,
        .map_fd = io_map_fd,
        .unmap_fd = io_unmap_fd,
        .fetch_fd = io_fetch_fd,
        .open_sysv_shm = io_open_sysv_shm,
        .dmabuf_resource = io_dmabuf_resource,
        .time_ms = io_time_ms,
    };
    self->srv = x11_server_create(hal, &io, options);
    if (!self->srv) {
        if (error) *error = -LINUX_ENOMEM;
        guest_fd_table_close_all(&self->files);
        free(self);
        return NULL;
    }
    return self;
}

X11Server *x11_kernel_server(X11Kernel *self) { return self ? self->srv : NULL; }

int x11_kernel_dispatch(X11Kernel *self, int *moved) {
    if (!self || !self->srv) {
        if (moved) *moved = 0;
        return -1;
    }
    self->moved = 0;
    for (;;) {
        int64_t conn = kernel_unix_service_accept(&self->service, self->listener);
        if (conn < 0) break;
        self->moved = 1;
        if (x11_server_add_client(self->srv, conn) < 0) guest_fd_close(&self->files, (int)conn);
    }
    int srv_moved = 0;
    int wait_ms = x11_server_dispatch(self->srv, &srv_moved);
    if (moved) *moved = self->moved || srv_moved;
    return wait_ms;
}

void x11_kernel_destroy(X11Kernel *self) {
    if (!self) return;
    if (self->srv) x11_server_destroy(self->srv);
    for (size_t i = 0; i < X11_VIEW_SLOTS; ++i) {
        if (self->views[i].view) {
            host_memory_unmap((unsigned char *)self->views[i].view - self->views[i].offset,
                              self->views[i].offset + self->views[i].size);
            self->views[i] = (X11View){0};
        }
    }
    guest_fd_table_close_all(&self->files);
    free(self);
}

// ── Snapshot Device (display.x11) ────────────────────────────────────────────

typedef struct {
    X11Kernel *xk;
    const struct KernelFiles *files;
    struct KernelSnapshotObject **shared_objects;
} XkSnapCtx;

static int xk_save_conn(void *ctx, int64_t conn, SnapshotWriter *out) {
    XkSnapCtx *c = ctx;
    return kernel_unix_service_snapshot_save(&c->xk->service, (int)conn, out);
}

static int xk_save_file(void *ctx, int64_t file, SnapshotWriter *out) {
    XkSnapCtx *c = ctx;
    const GuestFdResource *res = file >= 0 ? guest_fd_get(&c->xk->files, (int)file) : NULL;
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

static int xk_restore_conn(void *ctx, SnapshotReader *in, int64_t *out_conn) {
    XkSnapCtx *c = ctx;
    int fd = -1;
    int err = kernel_unix_service_snapshot_restore(&c->xk->service, c->shared_objects, in, &fd);
    *out_conn = err ? -1 : (int64_t)fd;
    return err;
}

static int xk_restore_file(void *ctx, SnapshotReader *in, int64_t *out_file) {
    XkSnapCtx *c = ctx;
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
    int fd = guest_fd_add(&c->xk->files, res, 0);
    if (fd < 0) {
        if (res.ops && res.ops->close) res.ops->close(res.metadata);
        return fd;
    }
    *out_file = (int64_t)fd;
    return 0;
}

int x11_kernel_snapshot_save(X11Kernel *self, SnapshotWriter *out) {
    if (!self || !self->srv || !out) return -LINUX_EINVAL;
    XkSnapCtx ctx = {.xk = self};
    X11SnapshotOps ops = {.ctx = &ctx, .save_conn = xk_save_conn, .save_file = xk_save_file};
    return x11_server_snapshot_save(self->srv, out, &ops);
}

int x11_kernel_snapshot_restore(X11Kernel *self, const struct KernelFiles *files,
                                struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    if (!self || !self->srv || !files || !in) return -LINUX_EINVAL;
    XkSnapCtx ctx = {.xk = self, .files = files, .shared_objects = shared_objects};
    X11SnapshotOps ops = {.ctx = &ctx, .restore_conn = xk_restore_conn, .restore_file = xk_restore_file};
    return x11_server_snapshot_restore(self->srv, in, &ops);
}

static int xk_dev_save(void *ctx, SnapshotWriter *out) {
    return x11_kernel_snapshot_save((X11Kernel *)ctx, out);
}

static int xk_dev_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                          struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    if (format_version != 1) return -LINUX_ENOTSUP;
    return x11_kernel_snapshot_restore((X11Kernel *)ctx, files, shared_objects, in);
}

void x11_kernel_present_gpu(X11Kernel *self) {
    if (self && self->srv) x11_present_gpu_windows(self->srv);
}

KernelSnapshotDevice x11_kernel_snapshot_device(X11Kernel *self, const char *instance_name) {
    return (KernelSnapshotDevice){
        .device_type = "display.x11",
        .instance_name = instance_name && instance_name[0] ? instance_name : "x11-0",
        .format_version = 1,
        .flags = SNAPSHOT_DEV_REQUIRED,
        .ctx = self,
        .save = xk_dev_save,
        .restore = xk_dev_restore,
    };
}
