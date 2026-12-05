#ifndef ELF_RUNTIME_DISPLAY_COCOA_H
#define ELF_RUNTIME_DISPLAY_COCOA_H

#include "../display_hal.h"
#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CocoaDisplay CocoaDisplay;

// Runs the application's initial Apple events on the main thread. Returns 1 for a
// selected snapshot, 0 for an ordinary launch and -1 for a rejected document.
int cocoa_launch_snapshot(char *out, size_t capacity);
CocoaDisplay *cocoa_display_create(void);
int cocoa_display_configure_file_drop(CocoaDisplay *d, const char *guest_root, const char *guest_home);
void cocoa_display_configure_file_export(CocoaDisplay *d, const char *instance_control);
// Wait for accepted file copies before stopping the Wayland compositor or removing the guest root.
void cocoa_display_drain_file_drops(CocoaDisplay *d);
void cocoa_display_set_callbacks(CocoaDisplay *d, const HostDisplayCallbacks *cb);
void cocoa_display_set_resize_trace(CocoaDisplay *d, HostResizeTrace trace);
void cocoa_display_set_surface_port(CocoaDisplay *d, uint32_t port);
HostDisplayHal cocoa_display_hal(CocoaDisplay *d);
// Must be called on the macOS main thread (thread 0).
void cocoa_display_run(CocoaDisplay *d);
// Thread-safe; causes cocoa_display_run() to exit cleanly.
void cocoa_display_stop(CocoaDisplay *d);
void cocoa_display_destroy(CocoaDisplay *d);

// Convert an Xvfb XWD v7 framebuffer file (e.g. /dev/shm/Xvfb_screen0) to PNG.
// Returns 0 on success, -1 on error.
int cocoa_xwd_to_png(const char *xwd_path, const char *png_path);

#ifdef __cplusplus
}
#endif

#endif
