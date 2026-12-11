#ifndef ELF_RUNTIME_WIN32_GUI_H
#define ELF_RUNTIME_WIN32_GUI_H

// Windows --gui Wayland compositor runner (display/wayland_kernel.h + display_win32.c / display_headless.c).

#include "core/snapshot/device.h"

#include <stddef.h>

struct Instance;
struct KernelFiles;

typedef struct Win32Gui Win32Gui;

Win32Gui *win32_gui_start(const char *mode, struct Instance *instance, struct KernelFiles *files,
                          int debug, char *why, size_t why_size);
void win32_gui_stop(Win32Gui *gui);
KernelSnapshotDevice win32_gui_snapshot_device(Win32Gui *gui);

#endif
