#ifndef ELF_RUNTIME_WAYLAND_H
#define ELF_RUNTIME_WAYLAND_H

#include "display_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WaylandCompositor WaylandCompositor;

// Create a host-side Wayland compositor bound to `socket_path` (an AF_UNIX stream socket).
// Calls into `hal` to create/update/destroy native windows; exposes `HostDisplayCallbacks`
// that the HAL invokes from the UI thread to feed mouse/keyboard/resize/close events back.
WaylandCompositor *wayland_compositor_create(const char *socket_path, const HostDisplayHal *hal);

// Fill `out` with thread-safe callbacks that push input/window events into `comp`.
void wayland_compositor_callbacks(WaylandCompositor *comp, HostDisplayCallbacks *out);

// Run the compositor event loop until wayland_compositor_stop() is called.
void wayland_compositor_run(WaylandCompositor *comp);

// Signal the compositor loop to stop (safe to call from any thread or signal handler).
void wayland_compositor_stop(WaylandCompositor *comp);

// Destroy the compositor, closing all clients and unlinking `socket_path`.
void wayland_compositor_destroy(WaylandCompositor *comp);

#ifdef __cplusplus
}
#endif

#endif
