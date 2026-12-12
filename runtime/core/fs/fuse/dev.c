// /dev/fuse (core/fs/fuse/dev.h).

#include "dev.h"
#include "conn.h"
#include "../../linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/fd/files.h"
#include "../../host_sync.h"
#include "core/instance/instance.h"
#include "core/task/task.h"
#include "core/task/sys_task.h"

#include <stdlib.h>
#include <string.h>

// One open of the device in this process.
typedef struct FuseDevice {
    KernelFuseConn conn;  // channel 0 until it is attached to a connection
    GuestFdTable *table;  // the process's descriptors (FUSE_DEV_IOC_CLONE)
    KernelFuseDevices *devices; // the opens it is one of
    unsigned open_flags;
    // Woken when a thread of this process queues a request (the channel's listener): poll and
    // epoll of the device in this process. Requests from other processes wake blocking reads,
    // which sleep on the channel itself (core/instance/channel.h, "Readiness").
    KernelWaiterQueue queue;
    struct FuseDevice *next;
} FuseDevice;

static void listener(void *context, uint32_t channel) {
    KernelFuseDevices *devices = context;
    kernel_mutex_lock(&devices->lock);
    for (FuseDevice *device = devices->first; device; device = device->next)
        if (device->conn.channel == channel) kernel_wq_notify(&device->queue, GUEST_EVENT_IN);
    kernel_mutex_unlock(&devices->lock);
}

static void attach(FuseDevice *device, uint32_t channel) {
    kernel_mutex_lock(&device->devices->lock);
    device->conn.channel = channel;
    kernel_mutex_unlock(&device->devices->lock);
    if (device->conn.channels->listener != listener)
        kernel_channel_listen(device->conn.channels, listener, device->devices);
}

// ---- KernelFileOps ------------------------------------------------------------------------------

static int device_after_fork(void *object, int in_child) {
    FuseDevice *device = object;
    if (in_child) {
        // The child is a holder of the connection as well, from now on.
        kernel_wq_init(&device->queue);
        if (device->conn.channel) {
            int error = kernel_fuse_conn_hold(&device->conn);
            if (error) return error;
        }
    }
    return 0;
}

static int64_t device_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    FuseDevice *device = object;
    if (!device->conn.channel) return -LINUX_EPERM;
    return kernel_fuse_conn_read(&device->conn, buffer, length, (device->open_flags & KOPEN_NONBLOCK) != 0,
                                 kernel_current);
}

static int64_t device_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    FuseDevice *device = object;
    if (!device->conn.channel) return -LINUX_EPERM;
    return kernel_fuse_conn_write(&device->conn, buffer, length);
}

static uint32_t device_poll_mask(void *object) {
    FuseDevice *device = object;
    if (!device->conn.channel) return GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
    uint32_t mask = GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
    if (kernel_fuse_conn_ready(&device->conn)) mask |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
    if (kernel_channel_aborted(device->conn.channels, device->conn.channel)) mask |= GUEST_EVENT_ERR;
    return mask;
}

static KernelWaiterQueue *device_wait_queue(void *object, int for_write) {
    (void)for_write;
    return &((FuseDevice *)object)->queue;
}

// The descriptors of the process that calls the ioctl: the calling thread's process's (KernelProcess.files),
// which in a host process that runs several guest processes (refactor/22-single-process.md, section
// 15) may be another than the one that opened the device; else the opener's.
static GuestFdTable *caller_table(const FuseDevice *device) {
    const KernelTask *task = kernel_current;
    GuestFdTable *table = task ? kernel_task_files(task)->table : NULL;
    return table ? table : device->table;
}

// FUSE_DEV_IOC_CLONE: this open joins the connection of the device open as descriptor `fd`.
static int clone_from(FuseDevice *device, int fd) {
    if (device->conn.channel) return -LINUX_EINVAL;
    const GuestFdResource *other = guest_fd_get(caller_table(device), fd);
    if (!other) return -LINUX_EINVAL; // as Linux, which looks the descriptor up for this
    int64_t channel = kernel_fuse_device_connection(other, 0);
    if (channel < 0) return (int)channel;
    KernelFuseConn conn = device->conn;
    conn.channel = (uint32_t)channel;
    int error = kernel_fuse_conn_hold(&conn);
    if (!error) attach(device, (uint32_t)channel);
    return error;
}

// FUSE_DEV_IOC_BACKING_OPEN, in Linux's order of checks: the backing file must be a host file,
// which the instance's broker holds for the processes that open it (Instance.hold_handle, as for
// a host file in flight in an AF_UNIX socket). Without a broker the ioctl answers EOPNOTSUPP, as
// a kernel built without passthrough does.
static int backing_open(FuseDevice *device, const FuseBackingMap *map) {
    if (!device->conn.instance->hold_handle) return -LINUX_EOPNOTSUPP;
    if (!device->conn.channel) return -LINUX_EPERM; // no connection agreed on passthrough
    if (map->flags || map->padding) return -LINUX_EINVAL;
    const GuestFdResource *file = guest_fd_get(caller_table(device), map->fd);
    if (!file) return -LINUX_EBADF;
    if (file->kind != GUEST_FILE_NATIVE) return -LINUX_EOPNOTSUPP; // nothing a client could import
    return kernel_fuse_backing_open(&device->conn, (int64_t)file->handle);
}

static int64_t device_ioctl(void *object, uint32_t request, void *argument) {
    FuseDevice *device = object;
    switch (request) {
    case KERNEL_FUSE_DEV_IOC_CLONE: {
        uint32_t fd;
        memcpy(&fd, argument, sizeof(fd));
        return clone_from(device, (int)fd);
    }
    case KERNEL_FUSE_DEV_IOC_BACKING_OPEN: {
        FuseBackingMap map;
        memcpy(&map, argument, sizeof(map));
        return backing_open(device, &map);
    }
    case KERNEL_FUSE_DEV_IOC_BACKING_CLOSE: {
        int32_t id;
        memcpy(&id, argument, sizeof(id));
        if (!device->conn.instance->hold_handle) return -LINUX_EOPNOTSUPP;
        return device->conn.channel ? kernel_fuse_backing_close(&device->conn, id) : -LINUX_EPERM;
    }
    default:
        return -LINUX_ENOTTY;
    }
}

static int device_get_flags(void *object) { return (int)((FuseDevice *)object)->open_flags; }

static int device_set_flags(void *object, unsigned flags) {
    FuseDevice *device = object;
    device->open_flags = (device->open_flags & KOPEN_ACCMODE) | (flags & KOPEN_NONBLOCK);
    return 0;
}

static int device_stat(void *object, KernelStat *out) {
    (void)object;
    memset(out, 0, sizeof(*out));
    out->ino = 108;
    out->mode = 0020666u;
    out->nlink = 1;
    out->rdev_major = KERNEL_FUSE_DEVICE_MAJOR;
    out->rdev_minor = KERNEL_FUSE_DEVICE_MINOR;
    out->rdev = ((uint64_t)out->rdev_major << 8) | out->rdev_minor;
    out->blksize = 4096;
    return 0;
}

static void device_close(void *object) {
    FuseDevice *device = object;
    KernelFuseDevices *devices = device->devices;
    kernel_mutex_lock(&devices->lock);
    for (FuseDevice **link = &devices->first; *link; link = &(*link)->next)
        if (*link == device) {
            *link = device->next;
            break;
        }
    kernel_mutex_unlock(&devices->lock);
    if (device->conn.channel) kernel_fuse_conn_release(&device->conn);
    kernel_wq_destroy(&device->queue);
    free(device);
}

static const KernelFileOps device_ops = {
    // The connection is the instance's (core/instance/channel.h); this open's flags are the process's, and
    // fork makes the child a holder of the connection too.
    .scope = KSCOPE_PROCESS,
    .after_fork = device_after_fork,
    .transfer_limit = KERNEL_CHANNEL_PAYLOAD,
    .read = device_read,
    .write = device_write,
    .ioctl = device_ioctl,
    .poll_mask = device_poll_mask,
    .wait_queue = device_wait_queue,
    .get_flags = device_get_flags,
    .set_flags = device_set_flags,
    .stat = device_stat,
    .close = device_close,
};

// ---- The device ---------------------------------------------------------------------------------

int kernel_fuse_device_open(struct Instance *instance, GuestFdTable *table, uint64_t kflags, KernelOpened *out) {
    KernelFuseDevices *devices = instance ? instance->fuse_devices : NULL;
    if (!devices) return -LINUX_ENODEV;
    KernelFuseConn conn;
    int error = kernel_fuse_conn_view(instance, 0, &conn);
    if (error) return error;
    FuseDevice *device = calloc(1, sizeof(*device));
    if (!device) return -LINUX_ENOMEM;
    *device = (FuseDevice){.conn = conn, .table = table, .devices = devices,
                           .open_flags = (unsigned)(kflags & (KOPEN_ACCMODE | KOPEN_NONBLOCK))};
    kernel_wq_init(&device->queue);
    kernel_mutex_lock(&devices->lock);
    device->next = devices->first;
    devices->first = device;
    kernel_mutex_unlock(&devices->lock);
    *out = (KernelOpened){.resource = {.metadata = device, .kind = GUEST_FILE_KERNEL, .ops = &device_ops}};
    return 0;
}

int64_t kernel_fuse_device_connection(const GuestFdResource *resource, int make) {
    if (!resource || resource->ops != &device_ops) return -LINUX_EINVAL;
    FuseDevice *device = resource->metadata;
    if (device->conn.channel) return device->conn.channel;
    if (!make) return -LINUX_EINVAL;
    int64_t channel = kernel_fuse_conn_open(device->conn.instance);
    if (channel < 0) return channel;
    attach(device, (uint32_t)channel);
    return channel;
}
