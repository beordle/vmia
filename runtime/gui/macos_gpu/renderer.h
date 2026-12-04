#ifndef VMIA_MACOS_GPU_RENDERER_H
#define VMIA_MACOS_GPU_RENDERER_H

#include <stdbool.h>

#include "../cocoa/display_cocoa.h"
#include "../wayland/wayland.h"

typedef struct MacVirgl MacVirgl;

// Paths remain owned by the session. Errors use host errno values.
MacVirgl *mac_virgl_create(const char *renderer, const char *frameworks, const char *socket_path, bool direct);
int mac_virgl_attach(MacVirgl *gpu);
void mac_virgl_set_display(MacVirgl *gpu, CocoaDisplay *display);
void mac_virgl_set_compositor(MacVirgl *gpu, WaylandCompositor *compositor, bool recover_crashes);
// Take ownership of a connected datagram socket, or pass -1 to only monitor
// the renderer. The controller owns device transitions until destroy joins it.
int mac_virgl_start_control(MacVirgl *gpu, int fd);
void mac_virgl_destroy(MacVirgl *gpu);

#endif
