#ifndef ELF_RUNTIME_WAYLAND_H
#define ELF_RUNTIME_WAYLAND_H

#include "../display_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct WaylandCompositor WaylandCompositor;

// Create a host-side Wayland compositor bound to `socket_path` (an AF_UNIX stream socket).
// Calls into `hal` to create/update/destroy native windows; exposes `HostDisplayCallbacks`
// that the HAL invokes from the UI thread to feed mouse/keyboard/resize/close events back.
WaylandCompositor *wayland_compositor_create(const char *socket_path, const HostDisplayHal *hal);
void wayland_compositor_set_resize_trace(WaylandCompositor *comp, HostResizeTrace trace);

// Enable before entering the event loop. The session controller calls the
// prepare and resume functions from a different thread.
void wayland_compositor_enable_gpu_lifecycle(WaylandCompositor *comp);
int wayland_compositor_prepare_gpu(WaylandCompositor *comp);
int wayland_compositor_resume_gpu(WaylandCompositor *comp, uint64_t generation);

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
