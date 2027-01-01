#ifndef ELF_RUNTIME_DISPLAY_HAL_H
#define ELF_RUNTIME_DISPLAY_HAL_H

#include <stddef.h>
#include <stdint.h>
#include "window_size_limits.h"

#ifdef __cplusplus
extern "C" {
#endif

// Linux evdev button codes used in Wayland wl_pointer.button
enum {
    DISPLAY_BTN_LEFT   = 0x110,
    DISPLAY_BTN_RIGHT  = 0x111,
    DISPLAY_BTN_MIDDLE = 0x112,
};

// Wayland wl_pointer.axis
enum {
    DISPLAY_AXIS_VERTICAL   = 0,
    DISPLAY_AXIS_HORIZONTAL = 1,
};

// XKB modifier mask bits (standard US-QWERTY keymap)
enum {
    DISPLAY_MOD_SHIFT = 1u << 0,
    DISPLAY_MOD_LOCK  = 1u << 1,
    DISPLAY_MOD_CTRL  = 1u << 2,
    DISPLAY_MOD_ALT   = 1u << 3,
    DISPLAY_MOD_META  = 1u << 6,
};

// XDG toplevel resize edge bitmask (matches xdg_toplevel_resize_edge)
enum {
    DISPLAY_EDGE_NONE         = 0,
    DISPLAY_EDGE_TOP          = 1,
    DISPLAY_EDGE_BOTTOM       = 2,
    DISPLAY_EDGE_LEFT         = 4,
    DISPLAY_EDGE_TOP_LEFT     = 5,
    DISPLAY_EDGE_BOTTOM_LEFT  = 6,
    DISPLAY_EDGE_RIGHT        = 8,
    DISPLAY_EDGE_TOP_RIGHT    = 9,
    DISPLAY_EDGE_BOTTOM_RIGHT = 10,
};

// Trackpad gesture kinds for on_gesture
enum {
    DISPLAY_GESTURE_MAGNIFY       = 1, // value = magnification delta
    DISPLAY_GESTURE_ROTATE        = 2, // value = rotation degrees
    DISPLAY_GESTURE_SWIPE         = 3, // mask = 1(up)|2(down)|4(left)|8(right), value = progress
    DISPLAY_GESTURE_SMART_MAGNIFY = 4, // two-finger double tap
};

// Trackpad event phases (matches IOHIDEventPhaseBits)
enum {
    DISPLAY_PHASE_NONE      = 0,
    DISPLAY_PHASE_BEGAN     = 1,
    DISPLAY_PHASE_CHANGED   = 2,
    DISPLAY_PHASE_ENDED     = 4,
    DISPLAY_PHASE_CANCELLED = 8,
    DISPLAY_PHASE_MAY_BEGIN = 128,
};

// A finger's phase for on_touch
enum {
    DISPLAY_TOUCH_DOWN   = 0,
    DISPLAY_TOUCH_MOTION = 1,
    DISPLAY_TOUCH_UP     = 2,
    DISPLAY_TOUCH_CANCEL = 3, // the host took the finger away (a gesture of its own, the window lost it)
};

typedef struct {
    void *ctx;
    void (*on_pointer_motion)(void *ctx, uint32_t win_id, double x, double y, uint32_t time_ms);
    void (*on_pointer_relative)(void *ctx, uint32_t win_id, double dx, double dy, uint32_t time_ms);
    // The answer to win_set_pointer_lock(1): `held` 1, the pointer is the window's now. 0: the host refused
    // for good, or the pointer is free again (its user's escape key); the guest asks anew if it wants it.
    void (*on_pointer_locked)(void *ctx, uint32_t win_id, int held);
    void (*on_pointer_button)(void *ctx, uint32_t win_id, uint32_t linux_button, uint32_t pressed, uint32_t time_ms);
    void (*on_pointer_axis)(void *ctx, uint32_t win_id, uint32_t axis, double value, uint32_t time_ms);
    void (*on_scroll_precise)(void *ctx, uint32_t win_id, double dx, double dy, uint32_t phase,
                              uint32_t momentum_phase, int is_precise, uint32_t time_ms);
    void (*on_gesture)(void *ctx, uint32_t win_id, uint32_t kind, double value, uint32_t mask,
                       uint32_t phase, uint32_t time_ms);
    void (*on_consumer_key)(void *ctx, uint32_t win_id, uint16_t usage_page, uint16_t usage,
                            uint32_t pressed, uint32_t time_ms);
    void (*on_pointer_leave)(void *ctx, uint32_t win_id);
    // A finger on a touchscreen of the host's (not a trackpad): `touch_id` names it from DOWN to UP
    // or CANCEL, at (x, y) in the window's logical pixels. A host without touch input never calls it;
    // one that has it calls it instead of making a pointer of the finger itself.
    void (*on_touch)(void *ctx, uint32_t win_id, uint32_t touch_id, uint32_t phase, double x, double y,
                     uint32_t time_ms);
    void (*on_key)(void *ctx, uint32_t win_id, uint32_t linux_keycode, uint32_t pressed,
                   uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t time_ms);
    // `cursor_begin` and `cursor_end` are byte offsets in `utf8`.
    void (*on_ime_preedit)(void *ctx, uint32_t win_id, const char *utf8, int32_t cursor_begin, int32_t cursor_end);
    void (*on_ime_commit)(void *ctx, uint32_t win_id, const char *utf8);
    void (*on_focus)(void *ctx, uint32_t win_id, int focused);
    void (*on_minimized)(void *ctx, uint32_t win_id, int minimized);
    void (*on_configure)(void *ctx, uint32_t win_id, int32_t width, int32_t height, int maximized, int resizing);
    void (*on_close)(void *ctx, uint32_t win_id);
    // Another program of the host set its clipboard. Before the key that pastes it, which finds it then.
    void (*on_clipboard_changed)(void *ctx);
    // Optional virtual trackpad gestures & phased precise scrolling (macOS/touchpad hosts).
    void (*on_scroll_phase)(void *ctx, uint32_t win_id, double dx, double dy,
                            uint32_t phase, uint32_t momentum_phase, uint32_t time_ms);
    void (*on_gesture_magnify)(void *ctx, uint32_t win_id, double magnification, uint32_t phase, uint32_t time_ms);
    void (*on_gesture_rotate)(void *ctx, uint32_t win_id, double rotation, uint32_t phase, uint32_t time_ms);
    void (*on_gesture_smart_magnify)(void *ctx, uint32_t win_id, uint32_t time_ms);
    // Optional: deliver a host file drop (text/uri-list, CRLF-separated) via wl_data_device DnD.
    void (*on_drop_files)(void *ctx, uint32_t win_id, double x, double y, const char *uri_list);
    // Optional: notify all clients of a host display DPI/scale or screen-size change.
    void (*on_scale_changed)(void *ctx, int32_t scale, int32_t width, int32_t height);
    // Optional: deliver a host-offloaded WebView event (UTF-8 JSON) back to the guest shim.
    void (*on_webview_event)(void *ctx, const char *json, size_t len);
} HostDisplayCallbacks;

typedef struct {
    uint32_t parent_id;
    int32_t x, y;
} HostPopupPlacement;

typedef struct {
    HostWindowSizeLimits limits; // Cocoa content coordinates, including guest decoration insets.
    int native_resize;
} HostWindowPolicy;

typedef struct {
    void *ctx;
    int (*win_create)(void *ctx, uint32_t win_id, int32_t width, int32_t height,
                      const char *title, int borderless, HostPopupPlacement popup, HostWindowPolicy policy);
    void (*win_destroy)(void *ctx, uint32_t win_id);
    void (*win_set_title)(void *ctx, uint32_t win_id, const char *title);
    void (*win_set_policy)(void *ctx, uint32_t win_id, HostWindowPolicy policy);
    void (*win_set_content_size)(void *ctx, uint32_t win_id, int32_t width, int32_t height);
    // A child window's coordinates are relative to its parent's content origin.
    void (*win_set_position)(void *ctx, uint32_t win_id, int32_t x, int32_t y);
    void (*win_begin_move)(void *ctx, uint32_t win_id);
    void (*win_begin_resize)(void *ctx, uint32_t win_id, uint32_t edges);
    void (*win_minimize)(void *ctx, uint32_t win_id);
    void (*win_set_maximized)(void *ctx, uint32_t win_id, int maximized);
    // Optional: the window has the whole screen (its content is the screen's size), or no longer.
    void (*win_set_fullscreen)(void *ctx, uint32_t win_id, int fullscreen);
    // Optional: the window takes text now, or no longer, and what of (zwp_text_input_v3's content hint and
    // purpose): an input method may work. Enabled anew, it has said of no caret yet.
    void (*win_set_text_input)(void *ctx, uint32_t win_id, int enabled, uint32_t hint, uint32_t purpose);
    // Where its caret is, in the window; all 0: a program that takes text has none to show.
    void (*win_set_ime_cursor_rect)(void *ctx, uint32_t win_id, int32_t x, int32_t y, int32_t w, int32_t h);
    // Optional: Wayland wp_cursor_shape_device_v1::shape (0 = hide cursor, 1 = default, 9 = text/I-beam, etc.).
    // A cursor that the guest draws itself is 1: the host shows its own.
    void (*win_set_cursor_shape)(void *ctx, uint32_t win_id, uint32_t shape);
    // Optional: the guest wants the pointer locked (zwp_locked_pointer_v1), or no longer. The host answers each 1
    // with on_pointer_locked, also when it has not let go since the last: it may be another lock of the guest's,
    // which waits for its own answer. While it is held it sends on_pointer_relative and no on_pointer_motion.
    void (*win_set_pointer_lock)(void *ctx, uint32_t win_id, int locked);
    // Pixels are little-endian ARGB8888 (memory order B, G, R, A) or XRGB8888 (B, G, R, X).
    // `scale` is the Wayland buffer_scale (1 or 2 for Retina HiDPI).
    void (*win_present_argb)(void *ctx, uint32_t win_id, const void *pixels,
                             int32_t width, int32_t height, int32_t stride,
                             int32_t scale, int has_alpha);
    // Optional: same as win_present_argb, plus clamped buffer-space damage rect (dx, dy, dw, dh).
    void (*win_present_argb_damage)(void *ctx, uint32_t win_id, const void *pixels,
                                    int32_t width, int32_t height, int32_t stride,
                                    int32_t scale, int has_alpha,
                                    int32_t dx, int32_t dy, int32_t dw, int32_t dh);
    // Optional: zero-copy presentation of a virtio-gpu resource (from zwp_linux_dmabuf_v1).
    void (*win_present_gpu)(void *ctx, uint32_t win_id, uint32_t gpu_resource,
                            int32_t width, int32_t height, int32_t scale, int has_alpha);
    int32_t (*get_scale)(void *ctx);
    void (*get_screen_size)(void *ctx, int32_t *width, int32_t *height);
    // Bidirectional host clipboard (UTF-8). clipboard_get_text returns heap buffer caller frees: what either
    // side set last, text or the kind below; setting one takes the other away.
    void (*clipboard_set_text)(void *ctx, const char *utf8, size_t len);
    char *(*clipboard_get_text)(void *ctx, size_t *out_len);
    // Optional: bidirectional rich clipboard (e.g. "image/png"). clipboard_get_mime returns heap buffer caller frees.
    void (*clipboard_set_mime)(void *ctx, const char *mime, const void *data, size_t len);
    void *(*clipboard_get_mime)(void *ctx, const char *mime, size_t *out_len);
    // Optional: zwp_idle_inhibit_manager_v1 active state (1 = prevent display sleep, 0 = allow).
    void (*set_idle_inhibit)(void *ctx, int active);
    // Optional: open an external HTTP/HTTPS URL on the host when running with a GUI.
    void (*open_url)(void *ctx, const char *url);
    // Optional: forward a guest-originated WebView command (UTF-8 JSON) to the host browser iframe manager.
    void (*webview_cmd)(void *ctx, const char *json, size_t len);
} HostDisplayHal;

#ifdef __cplusplus
}
#endif

#endif
