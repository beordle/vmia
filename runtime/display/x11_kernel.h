#ifndef ELF_RUNTIME_DISPLAY_X11_KERNEL_H
#define ELF_RUNTIME_DISPLAY_X11_KERNEL_H

// Kernel-socket runner for the in-host X11 display server (mirrors wayland_kernel.h).
// Listens on /tmp/.X11-unix/X0 inside the guest's AF_UNIX namespace via KernelUnixService.

#include "x11.h"
#include "core/snapshot/device.h"

struct Instance;
struct KernelFiles;
struct KernelSnapshotObject;
struct SnapshotWriter;
struct SnapshotReader;

typedef struct X11Kernel X11Kernel;

X11Kernel *x11_kernel_create(struct Instance *instance, struct KernelFiles *names, const char *path,
                             const HostDisplayHal *hal, const X11Options *options, int *error);
X11Server *x11_kernel_server(X11Kernel *self);
int x11_kernel_dispatch(X11Kernel *self, int *moved);
void x11_kernel_destroy(X11Kernel *self);
int x11_kernel_snapshot_save(X11Kernel *self, struct SnapshotWriter *out);
int x11_kernel_snapshot_restore(X11Kernel *self, const struct KernelFiles *files,
                                struct KernelSnapshotObject **shared_objects, struct SnapshotReader *in);
KernelSnapshotDevice x11_kernel_snapshot_device(X11Kernel *self, const char *instance_name);
void x11_kernel_present_gpu(X11Kernel *self);

#endif
