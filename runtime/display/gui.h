#ifndef ELF_RUNTIME_DISPLAY_GUI_H
#define ELF_RUNTIME_DISPLAY_GUI_H

// What --gui gives an instance on any host (refactor/40-display.md, sections 1 and 8): the Wayland
// compositor on the instance's sockets (wayland_kernel.h) unless wayland=off, and the instance's
// screen (screen.h: /dev/fb0 and its touchscreen) with screen=WxH, both drawing through the host's
// HostDisplayHal, and the host's input routed to the one whose window it is. A host's runner
// (gui_linux.c, gui_win32.c, gui_darwin.c, the WebAssembly workers) picks the HAL and calls
// display_gui_dispatch from its loop; nothing here knows a host.

#include "core/instance/run_spec.h"
#include "display_hal.h"
#include "wayland_kernel.h"

#include <stddef.h>

struct Instance;
struct KernelFiles;

typedef struct DisplayGui DisplayGui;

// The display of `settings` (run_gui_parse) on `hal`: makes RUN_DISPLAY_RUNTIME_DIR and the
// compositor's socket in it as the current task would (names: its file systems), and the instance's
// screen (kernel_screen_create) when the settings ask for one and it has none yet, before the guest
// runs. NULL with one line in `why` when one of them cannot be had.
DisplayGui *display_gui_create(const RunGui *settings, struct Instance *instance, struct KernelFiles *names,
                               const HostDisplayHal *hal, int debug, char *why, size_t why_size);
void display_gui_destroy(DisplayGui *gui);

// The callbacks the HAL calls with the host's input (*out): the screen's window's to the screen,
// an X11 window's (X11_WIN_ID_FLAG) to the X11 server, the others' to the compositor, and what is no
// window's to both. A finger on a window that is not the screen's is the pointer there, the first
// finger down only: neither server takes fingers. A host attaches these and no router of its own.
void display_gui_callbacks(DisplayGui *gui, HostDisplayCallbacks *out);
// The X11 server's callbacks (x11_server_callbacks), on a host that runs one.
void display_gui_set_x11(DisplayGui *gui, const HostDisplayCallbacks *x11);

// The compositor's turn and the screen's refresh. Returns in how many milliseconds it has something
// to do again (-1: not until a client or the host has), and whether it moved anything (*moved).
int display_gui_dispatch(DisplayGui *gui, int *moved);

// The compositor (for its snapshot device), or NULL with wayland=off.
WaylandKernel *display_gui_wayland(DisplayGui *gui);

#endif
