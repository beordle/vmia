#ifndef ELF_RUNTIME_DISPLAY_WAYLAND_KERNEL_H
#define ELF_RUNTIME_DISPLAY_WAYLAND_KERNEL_H

// The compositor on the instance's own AF_UNIX sockets (refactor/40-display.md): the runner of a
// host whose guests' sockets are core's (the WebAssembly host), where no host socket and no thread
// of the compositor's own exist. It listens at a path of the guest's file systems, holds what it is
// sent as descriptors of a table of its own (core/net/unix_socket.h, KernelUnixService), and runs
// when the worker's loop calls it, from the instance's thread, with no task current; on a host with threads, when
// a thread for it does (gui_darwin.c, gui_linux.c). The compositor's callbacks may be called from any thread.

#include "core/snapshot/device.h"
#include "wayland.h"

struct Instance;
struct KernelFiles;

typedef struct WaylandKernel WaylandKernel;

// A compositor that draws through `hal`, listening at `path`, resolved in `names` (whose node it
// makes) as the current task would. NULL, with *error a negative Linux errno, when it cannot.
WaylandKernel *wayland_kernel_create(struct Instance *instance, struct KernelFiles *names, const char *path,
                                     const HostDisplayHal *hal, const WaylandOptions *options, int *error);
WaylandCompositor *wayland_kernel_compositor(WaylandKernel *self);
// Takes new clients and does what is ready (wayland_compositor_dispatch). Returns in how many
// milliseconds it has something to do again (-1: not until a client or the host has), and whether
// it moved anything now (*moved): a client's request or event, which may let a guest thread run.
int wayland_kernel_dispatch(WaylandKernel *self, int *moved);
void wayland_kernel_destroy(WaylandKernel *self);

struct KernelSnapshotObject;
struct SnapshotWriter;
struct SnapshotReader;
int wayland_kernel_snapshot_save(WaylandKernel *self, struct SnapshotWriter *out);
int wayland_kernel_snapshot_restore(WaylandKernel *self, const struct KernelFiles *files,
                                    struct KernelSnapshotObject **shared_objects,
                                    struct SnapshotReader *in);

// Wraps `self` as a generic SNAPSHOT_DEVICE ("display.wayland", format_version=1, REQUIRED).
KernelSnapshotDevice wayland_kernel_snapshot_device(WaylandKernel *self, const char *instance_name);

#endif
