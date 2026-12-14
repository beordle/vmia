#ifndef ELF_RUNTIME_DISPLAY_COCOA_H
#define ELF_RUNTIME_DISPLAY_COCOA_H

#include "display_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct CocoaDisplay CocoaDisplay;

// `dump_png`: a file each presented frame is written to as PNG (--debug gui-dump-png), or NULL.
CocoaDisplay *cocoa_display_create(const char *dump_png);
void cocoa_display_set_callbacks(CocoaDisplay *d, const HostDisplayCallbacks *cb);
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
