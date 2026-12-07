#ifndef ELF_RUNTIME_CORE_FS_FUSE_DEV_H
#define ELF_RUNTIME_CORE_FS_FUSE_DEV_H

// /dev/fuse, the misc device 10:229 (refactor/12-fuse.md, section 2): the daemon's end of a FUSE
// connection (core/fs/fuse/conn.h). An open of the device is not attached to a connection yet,
// as on Linux: mount(2) with its descriptor as "fd=" makes the connection, and
// FUSE_DEV_IOC_CLONE attaches another open of the device to an existing one. Reads take
// requests, writes give replies and notifications; neither is split (KernelFileOps.transfer_limit).

#include "core/fs/fs.h"

#include <stdint.h>

struct Instance;

enum { KERNEL_FUSE_DEVICE_MAJOR = 10, KERNEL_FUSE_DEVICE_MINOR = 229 };

// The opens of the device in a process (Instance.fuse_devices), which the listener of its view of
// the instance's channels looks through (kernel_channel_listen): the processes that view serves
// share them, as they share the listener.
typedef struct KernelFuseDevices {
    KernelMutex lock;
    struct FuseDevice *first;
} KernelFuseDevices;

void kernel_fuse_devices_init(KernelFuseDevices *devices);
void kernel_fuse_devices_destroy(KernelFuseDevices *devices);

// Opens the device for the calling process (devfs's open of "fuse"), among the instance view's
// opens (Instance.fuse_devices; -ENODEV without them). `table` is the process's descriptors, which
// FUSE_DEV_IOC_CLONE looks in.
int kernel_fuse_device_open(struct Instance *instance, GuestFdTable *table, uint64_t kflags, KernelOpened *out);

// The connection of the device open as `resource`: the channel's handle, -EINVAL when `resource`
// is not /dev/fuse or, without `make`, not attached to a connection yet. With `make` (mount's
// "fd="), an open without one gets a new connection: -ENFILE when every channel is in use.
int64_t kernel_fuse_device_connection(const GuestFdResource *resource, int make);

#endif
