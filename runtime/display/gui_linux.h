#ifndef ELF_RUNTIME_LINUX_GUI_H
#define ELF_RUNTIME_LINUX_GUI_H

// Linux --gui runner: the host's display (display_x11.c, or display_headless.c), the Wayland
// compositor on the instance's sockets (wayland_kernel.h) unless wayland=off, and the instance's
// screen in a window (screen.h) when it has one (--gui=screen=WxH).

#include "core/instance/run_spec.h"
#include "core/snapshot/device.h"
#include "core/util/debug_options.h"

#include <stddef.h>

struct Instance;
struct KernelFiles;

typedef struct LinuxGui LinuxGui;

extern const DebugOptionInfo linux_gui_debug_options[];

LinuxGui *linux_gui_start(const RunGui *settings, struct Instance *instance, struct KernelFiles *files,
                          int debug, char *why, size_t why_size);
void linux_gui_stop(LinuxGui *gui);
KernelSnapshotDevice linux_gui_snapshot_device(LinuxGui *gui);

#endif
