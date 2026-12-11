#ifndef ELF_RUNTIME_LINUX_GUI_H
#define ELF_RUNTIME_LINUX_GUI_H

// Linux --gui Wayland compositor runner (display/wayland_kernel.h + display_x11.c / display_headless.c).

#include "core/snapshot/device.h"

#include <stddef.h>

struct Instance;
struct KernelFiles;

typedef struct LinuxGui LinuxGui;

LinuxGui *linux_gui_start(const char *mode, struct Instance *instance, struct KernelFiles *files,
                          int debug, char *why, size_t why_size);
void linux_gui_stop(LinuxGui *gui);
KernelSnapshotDevice linux_gui_snapshot_device(LinuxGui *gui);

#endif
