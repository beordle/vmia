#include "darwin_virtual_display.h"
#include "core/task/darwin_windowserver.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    atomic_flag lock;
    int attached;
    HostDisplayHal hal;
    int win_open;
    int32_t win_width;
    int32_t win_height;
    double last_x;
    double last_y;
    HostDisplayCallbacks inner_cb;
    int has_inner_cb;
} VirtualDisplayState;

static VirtualDisplayState vdisp = {.lock = ATOMIC_FLAG_INIT};

static void vdisp_lock(void) {
    while (atomic_flag_test_and_set_explicit(&vdisp.lock, memory_order_acquire)) {}
}

static void vdisp_unlock(void) {
    atomic_flag_clear_explicit(&vdisp.lock, memory_order_release);
}

static void vdisp_present_frame(void *ctx, uint32_t surface_id, uint32_t width, uint32_t height,
                                uint32_t bytes_per_row, uint32_t pixel_format,
                                const void *pixels, size_t size) {
    (void)ctx;
    (void)surface_id;
    (void)pixel_format;
    if (!pixels || !width || !height) return;
    uint32_t stride = bytes_per_row ? bytes_per_row : width * 4u;
    if (stride < width * 4u || (size_t)height * stride > size) return;

    vdisp_lock();
    if (!vdisp.attached || !vdisp.hal.win_present_argb) {
        vdisp_unlock();
        return;
    }
    HostDisplayHal hal = vdisp.hal;
    int need_create = !vdisp.win_open;
    int need_resize = vdisp.win_open && (vdisp.win_width != (int32_t)width || vdisp.win_height != (int32_t)height);
    if (need_create) {
        vdisp.win_open = 1;
        vdisp.win_width = (int32_t)width;
        vdisp.win_height = (int32_t)height;
    } else if (need_resize) {
        vdisp.win_width = (int32_t)width;
        vdisp.win_height = (int32_t)height;
    }
    vdisp_unlock();

    if (need_create && hal.win_create) {
        HostPopupPlacement popup = {0};
        HostWindowPolicy policy = {.native_resize = 1};
        (void)hal.win_create(hal.ctx, DARWIN_VDISP_WIN_PRIMARY, (int32_t)width, (int32_t)height,
                             "VMIA Virtual Desktop", 0, popup, policy);
    } else if (need_resize && hal.win_set_content_size) {
        hal.win_set_content_size(hal.ctx, DARWIN_VDISP_WIN_PRIMARY, (int32_t)width, (int32_t)height);
    }
    hal.win_present_argb(hal.ctx, DARWIN_VDISP_WIN_PRIMARY, pixels,
                         (int32_t)width, (int32_t)height, (int32_t)stride, 1, 1);
}

void darwin_virtual_display_attach(const HostDisplayHal *hal) {
    if (!hal) return;
    vdisp_lock();
    vdisp.hal = *hal;
    vdisp.attached = 1;
    vdisp.win_open = 0;
    vdisp.win_width = 0;
    vdisp.win_height = 0;
    vdisp_unlock();
    kernel_darwin_windowserver_set_sink(vdisp_present_frame, NULL);
}

void darwin_virtual_display_detach(void) {
    kernel_darwin_windowserver_set_sink(NULL, NULL);
    vdisp_lock();
    int was_open = vdisp.attached && vdisp.win_open;
    HostDisplayHal hal = vdisp.hal;
    vdisp.attached = 0;
    vdisp.win_open = 0;
    vdisp.win_width = 0;
    vdisp.win_height = 0;
    vdisp.has_inner_cb = 0;
    memset(&vdisp.hal, 0, sizeof(vdisp.hal));
    memset(&vdisp.inner_cb, 0, sizeof(vdisp.inner_cb));
    vdisp_unlock();
    if (was_open && hal.win_destroy) hal.win_destroy(hal.ctx, DARWIN_VDISP_WIN_PRIMARY);
}

uint32_t darwin_virtual_display_linux_key_to_macos(uint32_t k) {
    switch (k) {
    case 1: return 0x35;   // KEY_ESC -> kVK_Escape
    case 2: return 0x12;   // KEY_1 -> kVK_ANSI_1
    case 3: return 0x13;   // KEY_2 -> kVK_ANSI_2
    case 4: return 0x14;   // KEY_3 -> kVK_ANSI_3
    case 5: return 0x15;   // KEY_4 -> kVK_ANSI_4
    case 6: return 0x17;   // KEY_5 -> kVK_ANSI_5
    case 7: return 0x16;   // KEY_6 -> kVK_ANSI_6
    case 8: return 0x1a;   // KEY_7 -> kVK_ANSI_7
    case 9: return 0x1c;   // KEY_8 -> kVK_ANSI_8
    case 10: return 0x19;  // KEY_9 -> kVK_ANSI_9
    case 11: return 0x1d;  // KEY_0 -> kVK_ANSI_0
    case 12: return 0x1b;  // KEY_MINUS
    case 13: return 0x18;  // KEY_EQUAL
    case 14: return 0x33;  // KEY_BACKSPACE -> kVK_Delete
    case 15: return 0x30;  // KEY_TAB -> kVK_Tab
    case 16: return 0x0c;  // KEY_Q
    case 17: return 0x0d;  // KEY_W
    case 18: return 0x0e;  // KEY_E
    case 19: return 0x0f;  // KEY_R
    case 20: return 0x11;  // KEY_T
    case 21: return 0x10;  // KEY_Y
    case 22: return 0x20;  // KEY_U
    case 23: return 0x22;  // KEY_I
    case 24: return 0x1f;  // KEY_O
    case 25: return 0x23;  // KEY_P
    case 26: return 0x21;  // KEY_LEFTBRACE
    case 27: return 0x1e;  // KEY_RIGHTBRACE
    case 28: return 0x24;  // KEY_ENTER -> kVK_Return
    case 29: return 0x3b;  // KEY_LEFTCTRL -> kVK_Control
    case 30: return 0x00;  // KEY_A
    case 31: return 0x01;  // KEY_S
    case 32: return 0x02;  // KEY_D
    case 33: return 0x03;  // KEY_F
    case 34: return 0x05;  // KEY_G
    case 35: return 0x04;  // KEY_H
    case 36: return 0x26;  // KEY_J
    case 37: return 0x28;  // KEY_K
    case 38: return 0x25;  // KEY_L
    case 39: return 0x29;  // KEY_SEMICOLON
    case 40: return 0x27;  // KEY_APOSTROPHE
    case 41: return 0x32;  // KEY_GRAVE
    case 42: return 0x38;  // KEY_LEFTSHIFT -> kVK_Shift
    case 43: return 0x2a;  // KEY_BACKSLASH
    case 44: return 0x06;  // KEY_Z
    case 45: return 0x07;  // KEY_X
    case 46: return 0x08;  // KEY_C
    case 47: return 0x09;  // KEY_V
    case 48: return 0x0b;  // KEY_B
    case 49: return 0x2d;  // KEY_N
    case 50: return 0x2e;  // KEY_M
    case 51: return 0x2b;  // KEY_COMMA
    case 52: return 0x2f;  // KEY_DOT
    case 53: return 0x2c;  // KEY_SLASH
    case 54: return 0x3c;  // KEY_RIGHTSHIFT -> kVK_RightShift
    case 56: return 0x3a;  // KEY_LEFTALT -> kVK_Option
    case 57: return 0x31;  // KEY_SPACE -> kVK_Space
    case 58: return 0x39;  // KEY_CAPSLOCK -> kVK_CapsLock
    case 59: return 0x7a;  // KEY_F1
    case 60: return 0x78;  // KEY_F2
    case 61: return 0x63;  // KEY_F3
    case 62: return 0x76;  // KEY_F4
    case 63: return 0x60;  // KEY_F5
    case 64: return 0x61;  // KEY_F6
    case 65: return 0x62;  // KEY_F7
    case 66: return 0x64;  // KEY_F8
    case 67: return 0x65;  // KEY_F9
    case 68: return 0x6d;  // KEY_F10
    case 87: return 0x67;  // KEY_F11
    case 88: return 0x6f;  // KEY_F12
    case 97: return 0x3e;  // KEY_RIGHTCTRL -> kVK_RightControl
    case 100: return 0x3d; // KEY_RIGHTALT -> kVK_RightOption
    case 102: return 0x73; // KEY_HOME
    case 103: return 0x7e; // KEY_UP -> kVK_UpArrow
    case 104: return 0x74; // KEY_PAGEUP
    case 105: return 0x7b; // KEY_LEFT -> kVK_LeftArrow
    case 106: return 0x7c; // KEY_RIGHT -> kVK_RightArrow
    case 107: return 0x77; // KEY_END
    case 108: return 0x7d; // KEY_DOWN -> kVK_DownArrow
    case 109: return 0x79; // KEY_PAGEDOWN
    case 111: return 0x75; // KEY_DELETE -> kVK_ForwardDelete
    case 125: return 0x37; // KEY_LEFTMETA -> kVK_Command
    case 126: return 0x36; // KEY_RIGHTMETA -> kVK_RightCommand
    default: return 0xff;
    }
}

static int is_vdisp_win(uint32_t win_id) {
    return win_id >= DARWIN_VDISP_WIN_BASE;
}

static void cb_pointer_motion(void *ctx, uint32_t win_id, double x, double y, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        vdisp_lock();
        vdisp.last_x = x;
        vdisp.last_y = y;
        vdisp_unlock();
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_MOUSE_MOVE,
            .win_id = win_id,
            .x = x,
            .y = y,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_motion)
        vdisp.inner_cb.on_pointer_motion(vdisp.inner_cb.ctx, win_id, x, y, time_ms);
}

static void cb_pointer_button(void *ctx, uint32_t win_id, uint32_t linux_button, uint32_t pressed, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        vdisp_lock();
        double x = vdisp.last_x, y = vdisp.last_y;
        vdisp_unlock();
        uint32_t btn = 0;
        if (linux_button == DISPLAY_BTN_RIGHT) btn = 1;
        else if (linux_button == DISPLAY_BTN_MIDDLE) btn = 2;
        DarwinVirtualEvent ev = {
            .kind = pressed ? DARWIN_VEV_MOUSE_DOWN : DARWIN_VEV_MOUSE_UP,
            .win_id = win_id,
            .x = x,
            .y = y,
            .button = btn,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_button)
        vdisp.inner_cb.on_pointer_button(vdisp.inner_cb.ctx, win_id, linux_button, pressed, time_ms);
}

static void cb_pointer_axis(void *ctx, uint32_t win_id, uint32_t axis, double value, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_SCROLL,
            .win_id = win_id,
            .x = (axis == DISPLAY_AXIS_HORIZONTAL) ? value : 0.0,
            .y = (axis == DISPLAY_AXIS_VERTICAL) ? value : 0.0,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_axis)
        vdisp.inner_cb.on_pointer_axis(vdisp.inner_cb.ctx, win_id, axis, value, time_ms);
}

static void cb_pointer_leave(void *ctx, uint32_t win_id) {
    (void)ctx;
    if (is_vdisp_win(win_id)) return;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_leave)
        vdisp.inner_cb.on_pointer_leave(vdisp.inner_cb.ctx, win_id);
}

static void cb_key(void *ctx, uint32_t win_id, uint32_t linux_keycode, uint32_t pressed,
                   uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = pressed ? DARWIN_VEV_KEY_DOWN : DARWIN_VEV_KEY_UP,
            .win_id = win_id,
            .keycode = darwin_virtual_display_linux_key_to_macos(linux_keycode),
            .modifiers = mods_depressed | mods_latched | mods_locked,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_key)
        vdisp.inner_cb.on_key(vdisp.inner_cb.ctx, win_id, linux_keycode, pressed,
                              mods_depressed, mods_latched, mods_locked, time_ms);
}

static void cb_ime_preedit(void *ctx, uint32_t win_id, const char *utf8, int32_t cursor_begin, int32_t cursor_end) {
    (void)ctx;
    if (is_vdisp_win(win_id)) return;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_ime_preedit)
        vdisp.inner_cb.on_ime_preedit(vdisp.inner_cb.ctx, win_id, utf8, cursor_begin, cursor_end);
}

static void cb_ime_commit(void *ctx, uint32_t win_id, const char *utf8) {
    (void)ctx;
    if (is_vdisp_win(win_id)) return;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_ime_commit)
        vdisp.inner_cb.on_ime_commit(vdisp.inner_cb.ctx, win_id, utf8);
}

static void cb_focus(void *ctx, uint32_t win_id, int focused) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_FOCUS,
            .win_id = win_id,
            .focused = focused,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_focus)
        vdisp.inner_cb.on_focus(vdisp.inner_cb.ctx, win_id, focused);
}

static void cb_minimized(void *ctx, uint32_t win_id, int minimized) {
    (void)ctx;
    if (is_vdisp_win(win_id)) return;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_minimized)
        vdisp.inner_cb.on_minimized(vdisp.inner_cb.ctx, win_id, minimized);
}

static void cb_configure(void *ctx, uint32_t win_id, int32_t width, int32_t height, int maximized, int resizing) {
    (void)ctx;
    if (is_vdisp_win(win_id)) return;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_configure)
        vdisp.inner_cb.on_configure(vdisp.inner_cb.ctx, win_id, width, height, maximized, resizing);
}

static void cb_close(void *ctx, uint32_t win_id) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_WINDOW_CLOSE,
            .win_id = win_id,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_close)
        vdisp.inner_cb.on_close(vdisp.inner_cb.ctx, win_id);
}

static void cb_clipboard_changed(void *ctx) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_clipboard_changed)
        vdisp.inner_cb.on_clipboard_changed(vdisp.inner_cb.ctx);
}

void darwin_virtual_display_wrap_callbacks(const HostDisplayCallbacks *inner, HostDisplayCallbacks *out) {
    if (!out) return;
    vdisp_lock();
    if (inner) {
        vdisp.inner_cb = *inner;
        vdisp.has_inner_cb = 1;
    } else {
        memset(&vdisp.inner_cb, 0, sizeof(vdisp.inner_cb));
        vdisp.has_inner_cb = 0;
    }
    vdisp_unlock();
    *out = (HostDisplayCallbacks){
        .ctx = NULL,
        .on_pointer_motion = cb_pointer_motion,
        .on_pointer_button = cb_pointer_button,
        .on_pointer_axis = cb_pointer_axis,
        .on_pointer_leave = cb_pointer_leave,
        .on_key = cb_key,
        .on_ime_preedit = cb_ime_preedit,
        .on_ime_commit = cb_ime_commit,
        .on_focus = cb_focus,
        .on_minimized = cb_minimized,
        .on_configure = cb_configure,
        .on_close = cb_close,
        .on_clipboard_changed = cb_clipboard_changed,
    };
}
