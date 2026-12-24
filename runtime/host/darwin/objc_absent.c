// What the Objective-C units define (display/display_cocoa.m, host/darwin/gpu_metal.m), for a
// macOS vmia built without them: the release archive cross-built on Linux with zig
// (tools/build_macos_cross.sh), which has no SDK to compile Objective-C against. vmia refuses
// --gui with a window and --gpu before it starts anything (host/darwin/launch.c, unsupported());
// what is left here only says "none": no window, no Metal device. A guest that probes for a GPU
// finds none, as on a Mac without one (refactor/41-gpu.md).
#include "display/display_cocoa.h"
#include "host/darwin/gpu_metal.h"

#include <stddef.h>

CocoaDisplay *cocoa_display_create(const char *dump_png) {
    (void)dump_png;
    return NULL;
}

void cocoa_display_set_callbacks(CocoaDisplay *d, const HostDisplayCallbacks *cb) { (void)d, (void)cb; }

HostDisplayHal cocoa_display_hal(CocoaDisplay *d) {
    (void)d;
    return (HostDisplayHal){0};
}

void cocoa_display_run(CocoaDisplay *d) { (void)d; }

void cocoa_display_stop(CocoaDisplay *d) { (void)d; }

void cocoa_display_destroy(CocoaDisplay *d) { (void)d; }

int cocoa_xwd_to_png(const char *xwd_path, const char *png_path) {
    (void)xwd_path, (void)png_path;
    return -1;
}

int cocoa_clipboard_poll(int64_t *last_change_count, char *out_buf, size_t out_cap, size_t *out_len) {
    (void)last_change_count, (void)out_buf, (void)out_cap;
    if (out_len) *out_len = 0;
    return 0;
}

void cocoa_clipboard_write(const char *utf8, size_t len, int64_t *last_change_count) {
    (void)utf8, (void)len, (void)last_change_count;
}

void cocoa_open_url(const char *url) {
    (void)url;
}

int cocoa_plist_icon_file(const void *plist_bytes, size_t plist_len, char *out_name, size_t out_cap) {
    (void)plist_bytes, (void)plist_len, (void)out_name, (void)out_cap;
    return 0;
}

void cocoa_set_dock_icon_data(const void *image_bytes, size_t image_len) {
    (void)image_bytes, (void)image_len;
}

static void *no_device(void) { return NULL; }

// context_create alone is called before a context exists; every other entry is reached only
// through a context, and there is none.
const KernelGpuBackend darwin_host_metal_backend = {.name = "none", .context_create = no_device};

int darwin_host_metal_write_buffer(void *buf_obj, const void *data, size_t len) {
    (void)buf_obj, (void)data, (void)len;
    return -1;
}

int darwin_host_metal_read_buffer(void *buf_obj, void *data, size_t len, size_t *out_len) {
    (void)buf_obj, (void)data, (void)len, (void)out_len;
    return -1;
}

int darwin_host_metal_is_idle(void *vctx) {
    (void)vctx;
    return 1;
}

void darwin_host_metal_set_fence_shm(void *vctx, void *shm_ptr, size_t shm_size, int notify_wfd) {
    (void)vctx, (void)shm_ptr, (void)shm_size, (void)notify_wfd;
}

void darwin_host_metal_signal_fence(void *vctx, uint64_t fence) {
    (void)vctx, (void)fence;
}

void vmia_gpu_metal_flush_surfaces(void);
void vmia_gpu_metal_flush_surfaces(void) {}
