#ifndef ELF_RUNTIME_WIN32_GUI_H
#define ELF_RUNTIME_WIN32_GUI_H

// Windows --gui runner: the host's display (display_win32.c, or display_headless.c) with what --gui
// gives the instance on it (gui.h: the Wayland compositor, the instance's screen).

#include "core/snapshot/device.h"

#include <stddef.h>

struct Instance;
struct KernelFiles;

typedef struct Win32Gui Win32Gui;

// `gui`: --gui's settings (RunSpec.gui, run_gui_parse).
Win32Gui *win32_gui_start(const char *gui, struct Instance *instance, struct KernelFiles *files,
                          int debug, char *why, size_t why_size);
void win32_gui_stop(Win32Gui *gui);
KernelSnapshotDevice win32_gui_snapshot_device(Win32Gui *gui);

#endif
