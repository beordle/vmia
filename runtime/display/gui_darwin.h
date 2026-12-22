#ifndef ELF_RUNTIME_DARWIN_GUI_H
#define ELF_RUNTIME_DARWIN_GUI_H

// macOS --gui runner: the host's display (display_cocoa.m, or display_headless.c) with what --gui
// gives the instance on it (gui.h: the Wayland compositor, the instance's screen).

#include "core/snapshot/device.h"
#include "core/util/debug_options.h"
#include "display_hal.h"

#include <stddef.h>

struct Instance;
struct KernelFiles;

typedef struct DarwinGui DarwinGui;

// The display's debugging switches (core/util/debug_options.h), which the macOS workers list.
extern const DebugOptionInfo darwin_gui_debug_options[];

// Starts what --gui's settings `gui` (RunSpec.gui, run_gui_parse) ask for: the display "" is a
// native Cocoa window (when built with VMIA_HAS_COCOA), "headless" or "headless-once" offscreen.
DarwinGui *darwin_gui_start(const char *gui, struct Instance *instance, struct KernelFiles *files,
                            int debug, char *why, size_t why_size);
// Starts the in-instance Wayland compositor with a caller-supplied HostDisplayHal (e.g. an iOS
// UIKit/Metal view shell). If `out_callbacks` is non-NULL, fills it with input/window callbacks.
DarwinGui *darwin_gui_start_hal(const HostDisplayHal *hal, struct Instance *instance, struct KernelFiles *files,
                                int debug, HostDisplayCallbacks *out_callbacks, char *why, size_t why_size);
void darwin_gui_stop(DarwinGui *gui);
int darwin_gui_needs_main_loop(const DarwinGui *gui);
void darwin_gui_run_main_loop(DarwinGui *gui);
void darwin_gui_quit_main_loop(DarwinGui *gui);
KernelSnapshotDevice darwin_gui_snapshot_device(DarwinGui *gui);

#endif
