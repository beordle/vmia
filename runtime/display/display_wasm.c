// The WebAssembly host's display (display_wasm.h). Pixels are not copied here: the embedder reads a
// frame from the module's memory, where the client's buffer is (a memory object's bytes,
// host/wasm/memory_object.h), during the import, as HostDisplayHal.win_present_argb allows.
#include "display_wasm.h"

#include <stdlib.h>
#include <string.h>
#include <time.h>

#ifdef __wasm__
#define WASM_EXPORT(name) __attribute__((export_name(name)))
#define WASM_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))
#else
#define WASM_EXPORT(name)
#define WASM_IMPORT(name)
#endif

// What the embedder is asked of a window beside its pixels (display_request).
enum {
    REQUEST_MOVE = 1,     // the pointer's drag moves it (xdg_toplevel.move)
    REQUEST_RESIZE = 2,   // the drag resizes it from edges `argument` (xdg_toplevel.resize)
    REQUEST_MINIMIZE = 3,
    REQUEST_MAXIMIZE = 4, // `argument`: 1 maximized, 0 not
    REQUEST_FULLSCREEN = 5, // `argument`: 1 it has the screen, 0 no longer
};

// A window `id` of `width` x `height` logical pixels titled `title` (`length` bytes of UTF-8);
// `flags` bit 0: it draws its own decorations or has none; a popup is placed at (x, y) of its
// parent's content, `parent` (0: a toplevel). 0, or not 0 when it cannot be had.
WASM_IMPORT("display_create") int32_t display_create(uint32_t id, int32_t width, int32_t height, const char *title,
                                                     uint32_t length, uint32_t flags, uint32_t parent, int32_t x,
                                                     int32_t y);
WASM_IMPORT("display_destroy") void display_destroy(uint32_t id);
WASM_IMPORT("display_title") void display_title(uint32_t id, const char *title, uint32_t length);
WASM_IMPORT("display_resize") void display_resize(uint32_t id, int32_t width, int32_t height);
WASM_IMPORT("display_move") void display_move(uint32_t id, int32_t x, int32_t y);
// A frame of `width` x `height` pixels, `stride` bytes a row from `pixels`, little-endian ARGB8888
// (memory order B, G, R, A; X for A without `alpha`), at `scale` pixels a logical one. The bytes are
// the module's only during the call.
WASM_IMPORT("display_present") void display_present(uint32_t id, const void *pixels, int32_t width, int32_t height,
                                                    int32_t stride, int32_t scale, int32_t alpha);
WASM_IMPORT("display_present_gpu") void display_present_gpu(uint32_t id, uint32_t resource, int32_t width,
                                                            int32_t height, int32_t scale, int32_t alpha);
WASM_IMPORT("display_request") void display_request(uint32_t id, uint32_t what, uint32_t argument);
WASM_IMPORT("display_clipboard") void display_clipboard(const char *text, uint32_t length);

static struct {
    HostDisplayCallbacks callbacks;
    int attached;
    int32_t width, height, scale;
    char *clipboard;
    size_t clipboard_length;
} display = {.width = 1024, .height = 768, .scale = 1};

static uint32_t now_ms(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (uint32_t)((uint64_t)now.tv_sec * 1000u + (uint64_t)now.tv_nsec / 1000000u);
}

static int win_create(void *ctx, uint32_t id, int32_t width, int32_t height, const char *title, int borderless,
                      HostPopupPlacement popup, HostWindowPolicy policy) {
    (void)ctx, (void)policy;
    return display_create(id, width, height, title, (uint32_t)strlen(title), borderless ? 1u : 0u, popup.parent_id,
                          popup.x, popup.y);
}

static void win_destroy(void *ctx, uint32_t id) { (void)ctx, display_destroy(id); }
static void win_set_title(void *ctx, uint32_t id, const char *title) {
    (void)ctx, display_title(id, title, (uint32_t)strlen(title));
}
static void win_set_content_size(void *ctx, uint32_t id, int32_t width, int32_t height) {
    (void)ctx, display_resize(id, width, height);
}
static void win_set_position(void *ctx, uint32_t id, int32_t x, int32_t y) { (void)ctx, display_move(id, x, y); }
static void win_begin_move(void *ctx, uint32_t id) { (void)ctx, display_request(id, REQUEST_MOVE, 0); }
static void win_begin_resize(void *ctx, uint32_t id, uint32_t edges) {
    (void)ctx, display_request(id, REQUEST_RESIZE, edges);
}
static void win_minimize(void *ctx, uint32_t id) { (void)ctx, display_request(id, REQUEST_MINIMIZE, 0); }
static void win_set_maximized(void *ctx, uint32_t id, int maximized) {
    (void)ctx, display_request(id, REQUEST_MAXIMIZE, maximized ? 1u : 0u);
}
static void win_set_fullscreen(void *ctx, uint32_t id, int fullscreen) {
    (void)ctx, display_request(id, REQUEST_FULLSCREEN, fullscreen ? 1u : 0u);
}
static void win_present_argb(void *ctx, uint32_t id, const void *pixels, int32_t width, int32_t height, int32_t stride,
                             int32_t scale, int has_alpha) {
    (void)ctx, display_present(id, pixels, width, height, stride, scale, has_alpha ? 1 : 0);
}
static void win_present_gpu(void *ctx, uint32_t id, uint32_t resource, int32_t width, int32_t height,
                            int32_t scale, int has_alpha) {
    (void)ctx, display_present_gpu(id, resource, width, height, scale, has_alpha ? 1 : 0);
}
static int32_t get_scale(void *ctx) { return (void)ctx, display.scale; }
static void get_screen_size(void *ctx, int32_t *width, int32_t *height) {
    (void)ctx;
    *width = display.width;
    *height = display.height;
}
static void clipboard_set_text(void *ctx, const char *text, size_t length) {
    (void)ctx, display_clipboard(text, (uint32_t)length);
}
static char *clipboard_get_text(void *ctx, size_t *length) {
    (void)ctx;
    if (!display.clipboard) return NULL;
    char *copy = malloc(display.clipboard_length + 1);
    if (!copy) return NULL;
    memcpy(copy, display.clipboard, display.clipboard_length + 1);
    *length = display.clipboard_length;
    return copy;
}

HostDisplayHal wasm_display_hal(void) {
    return (HostDisplayHal){
        .win_create = win_create, .win_destroy = win_destroy, .win_set_title = win_set_title,
        .win_set_content_size = win_set_content_size, .win_set_position = win_set_position,
        .win_begin_move = win_begin_move, .win_begin_resize = win_begin_resize, .win_minimize = win_minimize,
        .win_set_maximized = win_set_maximized, .win_set_fullscreen = win_set_fullscreen, .win_present_argb = win_present_argb,
        .win_present_gpu = win_present_gpu, .get_scale = get_scale,
        .get_screen_size = get_screen_size, .clipboard_set_text = clipboard_set_text,
        .clipboard_get_text = clipboard_get_text,
    };
}

void wasm_display_attach(const HostDisplayCallbacks *callbacks) {
    display.attached = callbacks != NULL;
    if (callbacks) display.callbacks = *callbacks;
}

#define CALL(name, ...) \
    do { if (display.attached && display.callbacks.name) display.callbacks.name(display.callbacks.ctx, __VA_ARGS__); } while (0)

// ---- Input from the embedder -----------------------------------------------------------------------
// Coordinates are logical pixels of the window's content; buttons and keys are Linux's evdev codes
// (BTN_LEFT 0x110; KEY_A 30), modifiers DISPLAY_MOD_* (display_hal.h).

// The screen's size in logical pixels and its scale: what a new output tells clients, and what a
// window that fills the screen (a nested desktop) is configured to. Before the instance starts.
WASM_EXPORT("vmia_display_screen") void vmia_display_screen(int32_t width, int32_t height, int32_t scale) {
    if (width > 0 && height > 0) display.width = width, display.height = height;
    if (scale > 0) display.scale = scale;
}

WASM_EXPORT("vmia_display_motion") void vmia_display_motion(uint32_t id, double x, double y) {
    CALL(on_pointer_motion, id, x, y, now_ms());
}

WASM_EXPORT("vmia_display_button") void vmia_display_button(uint32_t id, uint32_t button, uint32_t pressed) {
    CALL(on_pointer_button, id, button, pressed, now_ms());
}

// `axis`: 0 vertical, 1 horizontal; `value` in logical pixels, positive down and right.
WASM_EXPORT("vmia_display_axis") void vmia_display_axis(uint32_t id, uint32_t axis, double value) {
    CALL(on_pointer_axis, id, axis, value, now_ms());
}

// A finger of the page's touchscreen: `touch` names it from down to up, `phase` DISPLAY_TOUCH_*.
WASM_EXPORT("vmia_display_touch") void vmia_display_touch(uint32_t id, uint32_t touch, uint32_t phase, double x,
                                                          double y) {
    CALL(on_touch, id, touch, phase, x, y, now_ms());
}

WASM_EXPORT("vmia_display_leave") void vmia_display_leave(uint32_t id) { CALL(on_pointer_leave, id); }

WASM_EXPORT("vmia_display_key") void vmia_display_key(uint32_t id, uint32_t key, uint32_t pressed, uint32_t depressed,
                                                     uint32_t locked) {
    CALL(on_key, id, key, pressed, depressed, 0, locked, now_ms());
}

WASM_EXPORT("vmia_display_focus") void vmia_display_focus(uint32_t id, uint32_t focused) {
    CALL(on_focus, id, focused != 0);
}

// The embedder sized the window (a drag of its edge, the page's window filling the screen).
WASM_EXPORT("vmia_display_configure") void vmia_display_configure(uint32_t id, int32_t width, int32_t height,
                                                                  uint32_t maximized, uint32_t resizing) {
    CALL(on_configure, id, width, height, maximized != 0, resizing != 0);
}

WASM_EXPORT("vmia_display_close") void vmia_display_close(uint32_t id) { CALL(on_close, id); }

// Text the host's clipboard has now (`length` bytes of UTF-8 at `text`, vmia_alloc's, the module's).
WASM_EXPORT("vmia_display_clipboard") void vmia_display_clipboard(char *text, uint32_t length) {
    char *copy = malloc((size_t)length + 1);
    if (copy) {
        memcpy(copy, text, length);
        copy[length] = 0;
        free(display.clipboard);
        display.clipboard = copy;
        display.clipboard_length = length;
    }
    free(text);
    if (display.attached && display.callbacks.on_clipboard_changed)
        display.callbacks.on_clipboard_changed(display.callbacks.ctx);
}
