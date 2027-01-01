// The WebAssembly host's display (display_wasm.h). Pixels are not copied here: the embedder reads a
// frame from the module's memory, where the client's buffer is (a memory object's bytes,
// host/wasm/memory_object.h), during the import, as HostDisplayHal.win_present_argb allows.
#include "display_wasm.h"
#include "darwin_virtual_display.h"

#include <stdlib.h>
#include <string.h>
#include "core/task/clock.h"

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
// parent's content, `parent` (0: a toplevel). The guest wants it no smaller than min_w x min_h and
// no greater than max_w x max_h (0: it does not say), as display_policy tells later. 0, or not 0 when it cannot be had.
WASM_IMPORT("display_create") int32_t display_create(uint32_t id, int32_t width, int32_t height, const char *title,
                                                     uint32_t length, uint32_t flags, uint32_t parent, int32_t x,
                                                     int32_t y, int32_t min_w, int32_t min_h, int32_t max_w, int32_t max_h);
WASM_IMPORT("display_destroy") void display_destroy(uint32_t id);
WASM_IMPORT("display_title") void display_title(uint32_t id, const char *title, uint32_t length);
WASM_IMPORT("display_resize") void display_resize(uint32_t id, int32_t width, int32_t height);
WASM_IMPORT("display_move") void display_move(uint32_t id, int32_t x, int32_t y);
// A frame of `width` x `height` pixels, `stride` bytes a row from `pixels`, little-endian ARGB8888
// (memory order B, G, R, A; X for A without `alpha`), at `scale` pixels a logical one. The bytes are
// the module's only during the call.
WASM_IMPORT("display_present") void display_present(uint32_t id, const void *pixels, int32_t width, int32_t height,
                                                    int32_t stride, int32_t scale, int32_t alpha,
                                                    int32_t dx, int32_t dy, int32_t dw, int32_t dh);
WASM_IMPORT("display_present_gpu") void display_present_gpu(uint32_t id, uint32_t resource, int32_t width,
                                                            int32_t height, int32_t scale, int32_t alpha);
WASM_IMPORT("display_request") void display_request(uint32_t id, uint32_t what, uint32_t argument);
WASM_IMPORT("display_clipboard") void display_clipboard(const char *text, uint32_t length);
WASM_IMPORT("display_clipboard_png") void display_clipboard_png(const void *data, uint32_t length);
WASM_IMPORT("display_idle_inhibit") void display_idle_inhibit(uint32_t active);
// The window takes text, or no longer: zwp_text_input_v3's content hint and purpose. Of where its caret is,
// display_ime_cursor tells after it; `enabled` anew, the caret of before is no more.
WASM_IMPORT("display_text_input") void display_text_input(uint32_t id, uint32_t enabled, uint32_t hint, uint32_t purpose);
WASM_IMPORT("display_ime_cursor") void display_ime_cursor(uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h);
WASM_IMPORT("display_cursor_shape") void display_cursor_shape(uint32_t id, uint32_t shape);
// The guest wants the pointer for the window, or no longer; the answer is vmia_display_pointer_locked.
WASM_IMPORT("display_pointer_lock") void display_pointer_lock(uint32_t id, uint32_t locked);
WASM_IMPORT("display_policy") void display_policy(uint32_t id, int32_t min_w, int32_t min_h, int32_t max_w, int32_t max_h);
WASM_IMPORT("display_webview_cmd") void display_webview_cmd(const char *json, uint32_t length);

static struct {
    HostDisplayCallbacks callbacks;
    int attached;
    int32_t width, height, scale;
    // The clipboard as the guest or the embedder set it last: text or, `png`, a picture. NULL: nothing yet.
    void *clipboard;
    size_t clipboard_length;
    int png;
} display = {.width = 1024, .height = 768, .scale = 1};

static uint32_t now_ms(void) {
    return (uint32_t)((uint64_t)kernel_clock_monotonic_ns() / 1000000u);
}

static int win_create(void *ctx, uint32_t id, int32_t width, int32_t height, const char *title, int borderless,
                      HostPopupPlacement popup, HostWindowPolicy policy) {
    (void)ctx;
    return display_create(id, width, height, title, (uint32_t)strlen(title), borderless ? 1u : 0u, popup.parent_id,
                          popup.x, popup.y, policy.limits.min_width, policy.limits.min_height, policy.limits.max_width,
                          policy.limits.max_height);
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
static void win_set_text_input(void *ctx, uint32_t id, int enabled, uint32_t hint, uint32_t purpose) {
    (void)ctx, display_text_input(id, enabled ? 1u : 0u, hint, purpose);
}
static void win_set_ime_cursor_rect(void *ctx, uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)ctx, display_ime_cursor(id, x, y, w, h);
}
static void win_set_cursor_shape(void *ctx, uint32_t id, uint32_t shape) {
    (void)ctx, display_cursor_shape(id, shape);
}
static void win_set_pointer_lock(void *ctx, uint32_t id, int locked) {
    (void)ctx, display_pointer_lock(id, locked ? 1u : 0u);
}
static void win_set_policy(void *ctx, uint32_t id, HostWindowPolicy policy) {
    (void)ctx, display_policy(id, policy.limits.min_width, policy.limits.min_height,
                              policy.limits.max_width, policy.limits.max_height);
}
static void win_present_argb(void *ctx, uint32_t id, const void *pixels, int32_t width, int32_t height, int32_t stride,
                             int32_t scale, int has_alpha) {
    (void)ctx, display_present(id, pixels, width, height, stride, scale, has_alpha ? 1 : 0, 0, 0, width, height);
}
static void win_present_argb_damage(void *ctx, uint32_t id, const void *pixels, int32_t width, int32_t height,
                                    int32_t stride, int32_t scale, int has_alpha,
                                    int32_t dx, int32_t dy, int32_t dw, int32_t dh) {
    (void)ctx, display_present(id, pixels, width, height, stride, scale, has_alpha ? 1 : 0, dx, dy, dw, dh);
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
static void clipboard_keep(const void *data, size_t length, int png) {
    void *copy = length ? malloc(length) : NULL;
    if (copy) memcpy(copy, data, length);
    free(display.clipboard);
    display.clipboard = copy;
    display.clipboard_length = copy ? length : 0;
    display.png = png;
}
static void *clipboard_copy(int png, size_t *length) {
    void *copy = display.clipboard && display.png == png ? malloc(display.clipboard_length + 1) : NULL;
    *length = copy ? display.clipboard_length : 0;
    if (!copy) return NULL;
    memcpy(copy, display.clipboard, display.clipboard_length);
    ((char *)copy)[display.clipboard_length] = 0;
    return copy;
}
static void clipboard_set_text(void *ctx, const char *text, size_t length) {
    (void)ctx;
    clipboard_keep(text, length, 0);
    display_clipboard(text, (uint32_t)length);
}
static char *clipboard_get_text(void *ctx, size_t *length) { return (void)ctx, clipboard_copy(0, length); }
static void clipboard_set_mime(void *ctx, const char *mime, const void *data, size_t length) {
    (void)ctx;
    if (strcmp(mime, "image/png") != 0 || !length) return;
    clipboard_keep(data, length, 1);
    display_clipboard_png(data, (uint32_t)length);
}
static void *clipboard_get_mime(void *ctx, const char *mime, size_t *length) {
    (void)ctx;
    *length = 0;
    return strcmp(mime, "image/png") ? NULL : clipboard_copy(1, length);
}
static void set_idle_inhibit(void *ctx, int active) {
    (void)ctx, display_idle_inhibit(active ? 1u : 0u);
}
static void webview_cmd(void *ctx, const char *json, size_t len) {
    (void)ctx;
    if (json && len > 0) display_webview_cmd(json, (uint32_t)len);
}

HostDisplayHal wasm_display_hal(void) {
    return (HostDisplayHal){
        .win_create = win_create, .win_destroy = win_destroy, .win_set_title = win_set_title,
        .win_set_content_size = win_set_content_size, .win_set_position = win_set_position,
        .win_begin_move = win_begin_move, .win_begin_resize = win_begin_resize, .win_minimize = win_minimize,
        .win_set_maximized = win_set_maximized, .win_set_fullscreen = win_set_fullscreen,
        .win_set_text_input = win_set_text_input, .win_set_ime_cursor_rect = win_set_ime_cursor_rect,
        .win_set_cursor_shape = win_set_cursor_shape, .win_set_pointer_lock = win_set_pointer_lock,
        .win_set_policy = win_set_policy,
        .win_present_argb = win_present_argb,
        .win_present_argb_damage = win_present_argb_damage,
        .win_present_gpu = win_present_gpu, .get_scale = get_scale,
        .get_screen_size = get_screen_size, .clipboard_set_text = clipboard_set_text,
        .clipboard_get_text = clipboard_get_text,
        .clipboard_set_mime = clipboard_set_mime, .clipboard_get_mime = clipboard_get_mime,
        .set_idle_inhibit = set_idle_inhibit,
        .webview_cmd = webview_cmd,
    };
}

void wasm_display_attach(const HostDisplayCallbacks *callbacks) {
    display.attached = callbacks != NULL;
    if (callbacks) {
        HostDisplayHal hal = wasm_display_hal();
        darwin_virtual_display_attach(&hal);
        darwin_virtual_display_wrap_callbacks(callbacks, &display.callbacks);
    } else {
        darwin_virtual_display_detach();
    }
}

#define CALL(name, ...) \
    do { if (display.attached && display.callbacks.name) display.callbacks.name(display.callbacks.ctx, __VA_ARGS__); } while (0)

// ---- Input from the embedder -----------------------------------------------------------------------
// Coordinates are logical pixels of the window's content; buttons and keys are Linux's evdev codes
// (BTN_LEFT 0x110; KEY_A 30), modifiers DISPLAY_MOD_* (display_hal.h).

// The screen's size in logical pixels and its scale: what a new output tells clients, and what a
// window that fills the screen (a nested desktop) is configured to. Before the instance starts.
WASM_EXPORT("vmia_display_screen") void vmia_display_screen(int32_t width, int32_t height, int32_t scale) {
    int changed = 0;
    if (width > 0 && height > 0 && (display.width != width || display.height != height)) {
        display.width = width;
        display.height = height;
        changed = 1;
    }
    if (scale > 0 && display.scale != scale) {
        display.scale = scale;
        changed = 1;
    }
    if (changed && display.attached)
        CALL(on_scale_changed, display.scale, display.width, display.height);
}

WASM_EXPORT("vmia_display_motion") void vmia_display_motion(uint32_t id, double x, double y) {
    CALL(on_pointer_motion, id, x, y, now_ms());
}

WASM_EXPORT("vmia_display_relative") void vmia_display_relative(uint32_t id, double dx, double dy) {
    CALL(on_pointer_relative, id, dx, dy, now_ms());
}

// The answer to display_pointer_lock: the window has the pointer (from now on vmia_display_relative and no
// vmia_display_motion), or it has it no longer, or never will for what was asked (HostDisplayCallbacks).
WASM_EXPORT("vmia_display_pointer_locked") void vmia_display_pointer_locked(uint32_t id, uint32_t held) {
    CALL(on_pointer_locked, id, held != 0);
}

WASM_EXPORT("vmia_display_button") void vmia_display_button(uint32_t id, uint32_t button, uint32_t pressed) {
    CALL(on_pointer_button, id, button, pressed, now_ms());
}

// `axis`: 0 vertical, 1 horizontal; `value` in logical pixels, positive down and right.
WASM_EXPORT("vmia_display_axis") void vmia_display_axis(uint32_t id, uint32_t axis, double value) {
    CALL(on_pointer_axis, id, axis, value, now_ms());
}

WASM_EXPORT("vmia_display_scroll_precise") void vmia_display_scroll_precise(uint32_t id, double dx, double dy,
                                                                            uint32_t phase, uint32_t momentum,
                                                                            uint32_t precise) {
    CALL(on_scroll_precise, id, dx, dy, phase, momentum, precise != 0, now_ms());
}

WASM_EXPORT("vmia_display_gesture") void vmia_display_gesture(uint32_t id, uint32_t kind, double value,
                                                              uint32_t mask, uint32_t phase) {
    CALL(on_gesture, id, kind, value, mask, phase, now_ms());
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

WASM_EXPORT("vmia_display_webview_event") void vmia_display_webview_event(char *json, uint32_t length) {
    if (json && length > 0) CALL(on_webview_event, json, length);
    free(json);
}

static void clipboard_given(void *data, uint32_t length, int png) {
    clipboard_keep(data, length, png);
    free(data);
    if (display.attached && display.callbacks.on_clipboard_changed)
        display.callbacks.on_clipboard_changed(display.callbacks.ctx);
}

// What the host's clipboard has now: text, or a picture as PNG (`length` bytes at `text` or `data`,
// vmia_alloc's, the module's). The window with the keyboard knows of it before a key that comes after.
WASM_EXPORT("vmia_display_clipboard") void vmia_display_clipboard(char *text, uint32_t length) {
    clipboard_given(text, length, 0);
}

WASM_EXPORT("vmia_display_clipboard_png") void vmia_display_clipboard_png(uint8_t *data, uint32_t length) {
    clipboard_given(data, length, 1);
}

// IME preedit (composition text, UTF-8 `length` bytes at `text`, vmia_alloc's, freed here).
WASM_EXPORT("vmia_display_ime_preedit") void vmia_display_ime_preedit(uint32_t id, char *text, uint32_t length,
                                                                      int32_t cursor_begin, int32_t cursor_end) {
    char *copy = malloc((size_t)length + 1);
    if (copy) {
        if (length) memcpy(copy, text, length);
        copy[length] = 0;
        CALL(on_ime_preedit, id, copy, cursor_begin, cursor_end);
        free(copy);
    }
    free(text);
}

// IME committed UTF-8 string (`length` bytes at `text`, vmia_alloc's, freed here).
WASM_EXPORT("vmia_display_ime_commit") void vmia_display_ime_commit(uint32_t id, char *text, uint32_t length) {
    char *copy = malloc((size_t)length + 1);
    if (copy) {
        if (length) memcpy(copy, text, length);
        copy[length] = 0;
        CALL(on_ime_commit, id, copy);
        free(copy);
    }
    free(text);
}

// Host file drop (RFC 2483 text/uri-list, `length` bytes at `uri_list`, vmia_alloc's, freed here).
WASM_EXPORT("vmia_display_drop_files") void vmia_display_drop_files(uint32_t id, double x, double y,
                                                                    char *uri_list, uint32_t length) {
    char *copy = malloc((size_t)length + 1);
    if (copy) {
        if (length) memcpy(copy, uri_list, length);
        copy[length] = 0;
        CALL(on_drop_files, id, x, y, copy);
        free(copy);
    }
    free(uri_list);
}
