#ifndef ELF_RUNTIME_LINUX_GUI_H
#define ELF_RUNTIME_LINUX_GUI_H

// Linux --gui runner: the host's display (display_x11.c, or display_headless.c), the Wayland
// compositor on the instance's sockets (wayland_kernel.h) unless wayland=off, and the instance's
// screen in a window (screen.h) when it has one (--gui=screen=WxH).

#include "core/instance/run_spec.h"
#include "core/snapshot/device.h"
#include "core/util/debug_options.h"

#include <stddef.h>
#include <stdio.h>

struct Instance;
struct KernelFiles;

typedef struct LinuxGui LinuxGui;

extern const DebugOptionInfo linux_gui_debug_options[];

// `dump_png`: where the headless display writes its frames (--debug gui-dump-png), open before the
// worker entered its sandbox, or NULL.
LinuxGui *linux_gui_start(const RunGui *settings, struct Instance *instance, struct KernelFiles *files,
                          int debug, FILE *dump_png, char *why, size_t why_size);
// Before the worker enters its sandbox: loads from the host's files what the display `settings`
// names will need (libX11 for an X11 window); linux_gui_start then opens no host library.
void linux_gui_prepare(const RunGui *settings);
void linux_gui_stop(LinuxGui *gui);
KernelSnapshotDevice linux_gui_snapshot_device(LinuxGui *gui);

#endif
