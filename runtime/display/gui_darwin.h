#ifndef ELF_RUNTIME_DARWIN_GUI_H
#define ELF_RUNTIME_DARWIN_GUI_H

// macOS --gui Wayland compositor runner (display/wayland_kernel.h + display_cocoa.m / display_headless.c).

#include <stddef.h>

struct Instance;
struct KernelFiles;

typedef struct DarwinGui DarwinGui;

// Starts the in-instance Wayland compositor at /run/vmia/wayland-0.
// `mode`: "" for native Cocoa window (when built with VMIA_HAS_COCOA), "headless" or "headless-once" for offscreen.
DarwinGui *darwin_gui_start(const char *mode, struct Instance *instance, struct KernelFiles *files,
                            int debug, char *why, size_t why_size);
void darwin_gui_stop(DarwinGui *gui);

#endif
