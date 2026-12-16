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

// Thread-safe host NSPasteboard / NSWorkspace helpers for bridging KernelDarwinClipboard and
// KernelDarwinOpenUrl in --gui=host mode.
// cocoa_clipboard_poll returns 1 if host clipboard changed since *last_change_count (updating it).
int cocoa_clipboard_poll(int64_t *last_change_count, char *out_buf, size_t out_cap, size_t *out_len);
void cocoa_clipboard_write(const char *utf8, size_t len, int64_t *last_change_count);
void cocoa_open_url(const char *url);
// Extract CFBundleIconFile / CFBundleIconName from an XML or binary Info.plist buffer.
// Returns 1 if written to out_name (appending .icns when no extension is present), 0 otherwise.
int cocoa_plist_icon_file(const void *plist_bytes, size_t plist_len, char *out_name, size_t out_cap);
// Decode an .icns / image buffer and apply it as the current process's macOS Dock tile icon.
void cocoa_set_dock_icon_data(const void *image_bytes, size_t image_len);

#ifdef __cplusplus
}
#endif

#endif
