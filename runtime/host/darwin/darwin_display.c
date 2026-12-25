#define _DARWIN_C_SOURCE
#include "darwin_display.h"

#include "abi/darwin/iokit.h"
#include "core/instance/instance.h"
#include "display/display_cocoa.h"
#include "instance_control.h"
#include "personality/darwin/shared.h"

#include <errno.h>
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

typedef struct {
    CocoaDisplay *display;
    HostDisplayHal hal;
    int control, error;
    _Atomic int closed;
    _Atomic uint64_t extent; // width in low word, height in high word
    uint32_t pointer_x, pointer_y, pointer_buttons; // Cocoa thread only
    uint8_t scroll_v, scroll_h;                     // Cocoa thread only (wrapping 8-bit wheel counters)
    uint8_t key_mods, keys[6];                      // Cocoa thread only (USB HID boot keyboard report)
    int pointer_error;
} InstanceDisplay;

static uint32_t instance_pointer_axis(double offset, uint32_t length) {
    if (!(offset > 0)) return 0;
    if (offset >= length) return DARWIN_HID_POINTER_AXIS_MAX;
    return (uint32_t)(offset * DARWIN_HID_POINTER_AXIS_MAX / length);
}

static int instance_display_disconnected(int error) {
    return error == ECONNRESET || error == ECONNREFUSED || error == EPIPE;
}

static void instance_display_pointer_send(InstanceDisplay *viewer, int button_changed) {
    uint32_t packed = (viewer->pointer_buttons & 7u) | ((uint32_t)viewer->scroll_v << 8) | ((uint32_t)viewer->scroll_h << 16);
    int error = darwin_instance_pointer(viewer->control, viewer->pointer_x, viewer->pointer_y, packed);
    if (error && (!button_changed && (error == EAGAIN || error == ENOBUFS))) return;
    if (instance_display_disconnected(error)) {
        atomic_store(&viewer->closed, 1);
        return;
    }
    if (error && !viewer->pointer_error) {
        viewer->pointer_error = error;
        cocoa_display_stop(viewer->display);
    }
}

static void instance_display_motion(void *context, uint32_t window, double x, double y, uint32_t time_ms) {
    (void)window;
    (void)time_ms;
    InstanceDisplay *viewer = context;
    uint64_t extent = atomic_load(&viewer->extent);
    if (!extent) return;
    uint32_t new_x = instance_pointer_axis(x, (uint32_t)extent);
    uint32_t new_y = instance_pointer_axis(y, (uint32_t)(extent >> 32));
    if (new_x == viewer->pointer_x && new_y == viewer->pointer_y) return;
    viewer->pointer_x = new_x;
    viewer->pointer_y = new_y;
    instance_display_pointer_send(viewer, 0);
}

static void instance_display_button(void *context, uint32_t window, uint32_t button, uint32_t pressed,
                                    uint32_t time_ms) {
    (void)window;
    (void)time_ms;
    InstanceDisplay *viewer = context;
    uint32_t mask;
    switch (button) {
    case DISPLAY_BTN_LEFT: mask = 1; break;
    case DISPLAY_BTN_RIGHT: mask = 2; break;
    case DISPLAY_BTN_MIDDLE: mask = 4; break;
    default: return;
    }
    uint32_t buttons = pressed ? viewer->pointer_buttons | mask : viewer->pointer_buttons & ~mask;
    if (buttons == viewer->pointer_buttons) return;
    viewer->pointer_buttons = buttons;
    instance_display_pointer_send(viewer, 1);
}

static void instance_display_axis(void *context, uint32_t window, uint32_t axis, double value, uint32_t time_ms) {
    (void)window;
    (void)time_ms;
    InstanceDisplay *viewer = context;
    int32_t delta = (int32_t)(value / 8.0);
    if (!delta && value != 0.0) delta = value > 0.0 ? 1 : -1;
    if (delta > 64) delta = 64;
    if (delta < -64) delta = -64;
    if (!delta) return;
    if (axis == DISPLAY_AXIS_VERTICAL) viewer->scroll_v = (uint8_t)(viewer->scroll_v + (uint8_t)delta);
    else if (axis == DISPLAY_AXIS_HORIZONTAL) viewer->scroll_h = (uint8_t)(viewer->scroll_h + (uint8_t)delta);
    else return;
    instance_display_pointer_send(viewer, 0);
}

static int32_t double_to_fixed16(double v) {
    double scaled = v * 65536.0;
    if (scaled > (double)INT32_MAX) return INT32_MAX;
    if (scaled < (double)INT32_MIN) return INT32_MIN;
    return (int32_t)scaled;
}

static void instance_display_scroll_precise(void *context, uint32_t window, double dx, double dy,
                                            uint32_t phase, uint32_t momentum_phase, int is_precise,
                                            uint32_t time_ms) {
    (void)window; (void)time_ms;
    InstanceDisplay *viewer = context;
    uint32_t flags = (phase & 0xffu) | ((momentum_phase & 0xffu) << 8) | (is_precise ? (1u << 16) : 0u);
    int error = darwin_instance_hid_event(viewer->control, KERNEL_DARWIN_HID_EV_SCROLL, flags,
                                          double_to_fixed16(dx), double_to_fixed16(dy), 0);
    if (instance_display_disconnected(error)) atomic_store(&viewer->closed, 1);
}

static void instance_display_gesture(void *context, uint32_t window, uint32_t kind, double value,
                                     uint32_t mask, uint32_t phase, uint32_t time_ms) {
    (void)window; (void)time_ms;
    InstanceDisplay *viewer = context;
    uint32_t hid_kind = 0;
    int32_t x = 0, y = 0, z = 0;
    switch (kind) {
    case DISPLAY_GESTURE_MAGNIFY:
        hid_kind = KERNEL_DARWIN_HID_EV_SCALE;
        x = double_to_fixed16(value);
        break;
    case DISPLAY_GESTURE_ROTATE:
        hid_kind = KERNEL_DARWIN_HID_EV_ROTATION;
        y = double_to_fixed16(value);
        break;
    case DISPLAY_GESTURE_SWIPE:
        hid_kind = KERNEL_DARWIN_HID_EV_SWIPE;
        x = double_to_fixed16(value);
        z = (int32_t)mask;
        break;
    case DISPLAY_GESTURE_SMART_MAGNIFY:
        hid_kind = KERNEL_DARWIN_HID_EV_ZOOM_TOGGLE;
        break;
    default:
        return;
    }
    int error = darwin_instance_hid_event(viewer->control, hid_kind, phase & 0xffu, x, y, z);
    if (instance_display_disconnected(error)) atomic_store(&viewer->closed, 1);
}

static void instance_display_consumer_key(void *context, uint32_t window, uint16_t usage_page, uint16_t usage,
                                          uint32_t pressed, uint32_t time_ms) {
    (void)window; (void)time_ms;
    InstanceDisplay *viewer = context;
    int error = darwin_instance_hid_event(viewer->control, KERNEL_DARWIN_HID_EV_CONSUMER_KEY,
                                          pressed ? 1u : 0u, (int32_t)usage_page, (int32_t)usage, 0);
    if (instance_display_disconnected(error)) atomic_store(&viewer->closed, 1);
}

// Standard Linux evdev keycode -> USB HID Usage ID (Page 0x07), cross-platform across all hosts.
static uint8_t linux_key_to_hid(uint32_t code, uint8_t *mod_bit) {
    *mod_bit = 0;
    switch (code) {
    case 29: *mod_bit = 0x01; return 0; // LCtrl
    case 42: *mod_bit = 0x02; return 0; // LShift
    case 56: *mod_bit = 0x04; return 0; // LAlt
    case 125: *mod_bit = 0x08; return 0; // LMeta/Cmd
    case 97: *mod_bit = 0x10; return 0; // RCtrl
    case 54: *mod_bit = 0x20; return 0; // RShift
    case 100: *mod_bit = 0x40; return 0; // RAlt
    case 126: *mod_bit = 0x80; return 0; // RMeta/Cmd
    default: break;
    }
    static const uint8_t map[128] = {
        [1] = 0x29,  // ESC
        [2] = 0x1e, [3] = 0x1f, [4] = 0x20, [5] = 0x21, [6] = 0x22, // 1..5
        [7] = 0x23, [8] = 0x24, [9] = 0x25, [10] = 0x26, [11] = 0x27, // 6..0
        [12] = 0x2d, [13] = 0x2e, [14] = 0x2a, [15] = 0x2b, // -, =, Backspace, Tab
        [16] = 0x14, [17] = 0x1a, [18] = 0x08, [19] = 0x15, [20] = 0x17, // Q W E R T
        [21] = 0x1c, [22] = 0x18, [23] = 0x0c, [24] = 0x12, [25] = 0x13, // Y U I O P
        [26] = 0x2f, [27] = 0x30, [28] = 0x28, // [ ] Enter
        [30] = 0x04, [31] = 0x16, [32] = 0x07, [33] = 0x09, [34] = 0x0a, // A S D F G
        [35] = 0x0b, [36] = 0x0d, [37] = 0x0e, [38] = 0x0f, [39] = 0x33, // H J K L ;
        [40] = 0x34, [41] = 0x35, [43] = 0x31, // ' ` backslash
        [44] = 0x1d, [45] = 0x1b, [46] = 0x06, [47] = 0x19, [48] = 0x05, // Z X C V B
        [49] = 0x11, [50] = 0x10, [51] = 0x36, [52] = 0x37, [53] = 0x38, // N M , . /
        [57] = 0x2c, [58] = 0x39, // Space, CapsLock
        [59] = 0x3a, [60] = 0x3b, [61] = 0x3c, [62] = 0x3d, [63] = 0x3e, [64] = 0x3f, // F1..F6
        [65] = 0x40, [66] = 0x41, [67] = 0x42, [68] = 0x43, [87] = 0x44, [88] = 0x45, // F7..F12
        [102] = 0x4a, [103] = 0x52, [104] = 0x4b, [105] = 0x50, [106] = 0x4f, // Home Up PgUp Left Right
        [107] = 0x4d, [108] = 0x51, [109] = 0x4e, [111] = 0x4c, // End Down PgDn Delete
    };
    return code < 128 ? map[code] : 0;
}

static void instance_display_keyboard_send(InstanceDisplay *viewer) {
    uint8_t bytes[8] = {viewer->key_mods, 0,
                        viewer->keys[0], viewer->keys[1], viewer->keys[2],
                        viewer->keys[3], viewer->keys[4], viewer->keys[5]};
    uint64_t report = 0;
    memcpy(&report, bytes, 8);
    int error = darwin_instance_keyboard(viewer->control, report);
    if (instance_display_disconnected(error)) atomic_store(&viewer->closed, 1);
}

static void instance_display_key(void *context, uint32_t window, uint32_t linux_keycode, uint32_t pressed,
                                 uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked,
                                 uint32_t time_ms) {
    (void)window; (void)mods_depressed; (void)mods_latched; (void)mods_locked; (void)time_ms;
    InstanceDisplay *viewer = context;
    uint8_t mod_bit = 0;
    uint8_t hid = linux_key_to_hid(linux_keycode, &mod_bit);
    if (mod_bit) {
        uint8_t next = pressed ? (uint8_t)(viewer->key_mods | mod_bit) : (uint8_t)(viewer->key_mods & ~mod_bit);
        if (next == viewer->key_mods) return;
        viewer->key_mods = next;
        instance_display_keyboard_send(viewer);
        return;
    }
    if (!hid) return;
    if (pressed) {
        for (int i = 0; i < 6; ++i) if (viewer->keys[i] == hid) return;
        for (int i = 0; i < 6; ++i) {
            if (!viewer->keys[i]) {
                viewer->keys[i] = hid;
                instance_display_keyboard_send(viewer);
                return;
            }
        }
    } else {
        for (int i = 0; i < 6; ++i) {
            if (viewer->keys[i] == hid) {
                viewer->keys[i] = 0;
                instance_display_keyboard_send(viewer);
                return;
            }
        }
    }
}

static void instance_display_sync_clipboard(InstanceDisplay *viewer) {
    if (!viewer->hal.clipboard_get_text) return;
    size_t len = 0;
    char *text = viewer->hal.clipboard_get_text(viewer->hal.ctx, &len);
    if (!text) return;
    darwin_instance_clipboard_set(viewer->control, text, len);
    free(text);
}

static void instance_display_clipboard_changed(void *context) {
    instance_display_sync_clipboard(context);
}

static void instance_display_configure(void *context, uint32_t window, int32_t width, int32_t height,
                                       int maximized, int resizing) {
    (void)window; (void)maximized; (void)resizing;
    InstanceDisplay *viewer = context;
    if (width < 320 || height < 240) return;
    int32_t scale = viewer->hal.get_scale ? viewer->hal.get_scale(viewer->hal.ctx) : 1;
    if (scale < 1) scale = 1;
    atomic_store(&viewer->extent, (uint32_t)width | ((uint64_t)(uint32_t)height << 32));
    darwin_instance_display_resize(viewer->control, (uint32_t)width, (uint32_t)height, (uint32_t)scale);
}

static void instance_display_focus(void *context, uint32_t window, int focused) {
    (void)window;
    InstanceDisplay *viewer = context;
    if (focused) {
        instance_display_sync_clipboard(viewer);
        return;
    }
    if (viewer->pointer_buttons) {
        viewer->pointer_buttons = 0;
        instance_display_pointer_send(viewer, 1);
    }
    if (viewer->key_mods || viewer->keys[0] || viewer->keys[1] || viewer->keys[2] ||
        viewer->keys[3] || viewer->keys[4] || viewer->keys[5]) {
        viewer->key_mods = 0;
        memset(viewer->keys, 0, sizeof(viewer->keys));
        instance_display_keyboard_send(viewer);
    }
}

static void instance_display_close(void *context, uint32_t window) {
    (void)window;
    InstanceDisplay *viewer = context;
    atomic_store(&viewer->closed, 1);
}

static int present_instance_frame(InstanceDisplay *viewer, int file, const DarwinInstanceFrame *frame, int first) {
    struct stat st;
    if (fstat(file, &st)) return errno;
    uint64_t pixels_size = (uint64_t)frame->stride * frame->height;
    if (!S_ISREG(st.st_mode) || st.st_size < 0 || !frame->serial || !frame->width || !frame->height ||
        frame->width > INT32_MAX / 4 || frame->height > INT32_MAX || frame->stride > INT32_MAX ||
        frame->stride < frame->width * 4 || frame->pixel_offset > (uint64_t)st.st_size ||
        pixels_size > (uint64_t)st.st_size - frame->pixel_offset || pixels_size > SIZE_MAX - frame->pixel_offset)
        return EPROTO;
    size_t size = (size_t)(frame->pixel_offset + pixels_size);
    const uint8_t *view = mmap(NULL, size, PROT_READ, MAP_PRIVATE, file, 0);
    if (view == MAP_FAILED) return errno;
    HostDisplayHal *hal = &viewer->hal;
    if (first) atomic_store(&viewer->extent, frame->width | ((uint64_t)frame->height << 32));
    if (first && hal->win_create(hal->ctx, 1, (int32_t)frame->width, (int32_t)frame->height,
                                "VMIA", 0, (HostPopupPlacement){0},
                                (HostWindowPolicy){.native_resize = 1})) {
        munmap((void *)view, size);
        return EIO;
    }
    hal->win_present_argb(hal->ctx, 1, view + frame->pixel_offset, (int32_t)frame->width, (int32_t)frame->height,
                          (int32_t)frame->stride, 1, 0);
    if (first) fprintf(stderr, "vmia: display: first frame %ux%u\n", frame->width, frame->height);
    munmap((void *)view, size);
    return 0;
}

static void *instance_display_run(void *context) {
    InstanceDisplay *viewer = context;
    uint64_t previous = 0, cb_serial = 0, url_serial = 0;
    unsigned cb_ticks = 0;
    const struct timespec refresh_interval = {.tv_nsec = 33000000};
    while (!atomic_load(&viewer->closed)) {
        DarwinInstanceFrame frame;
        int file;
        int error = darwin_instance_display_frame(viewer->control, previous, &frame, &file);
        if (!error) {
            error = present_instance_frame(viewer, file, &frame, !previous);
            close(file);
            if (!error) previous = frame.serial;
        }
        if (instance_display_disconnected(error)) break;
        if (error && error != EAGAIN && error != ENOBUFS) {
            viewer->error = error;
            break;
        }
        if (++cb_ticks >= 6) {
            cb_ticks = 0;
            char cb_buf[DARWIN_INSTANCE_CLIPBOARD_MAX];
            uint64_t next_serial = cb_serial;
            uint32_t origin = 0;
            size_t cb_len = 0;
            if (!darwin_instance_clipboard_get(viewer->control, cb_serial, &next_serial, &origin,
                                               cb_buf, sizeof(cb_buf), &cb_len)) {
                cb_serial = next_serial;
                if (origin == 2 && viewer->hal.clipboard_set_text)
                    viewer->hal.clipboard_set_text(viewer->hal.ctx, cb_buf, cb_len);
            }
            char url_buf[DARWIN_INSTANCE_OPEN_URL_MAX + 1];
            uint64_t next_url_serial = url_serial;
            size_t url_len = 0;
            if (!darwin_instance_open_url_get(viewer->control, url_serial, &next_url_serial,
                                              url_buf, DARWIN_INSTANCE_OPEN_URL_MAX, &url_len)) {
                url_serial = next_url_serial;
                if (url_len > 0 && viewer->hal.open_url) {
                    url_buf[url_len] = '\0';
                    viewer->hal.open_url(viewer->hal.ctx, url_buf);
                }
            }
        }
        nanosleep(&refresh_interval, NULL);
    }
    cocoa_display_stop(viewer->display);
    return NULL;
}

int darwin_display_viewer(const char *control_path, const char *dump_png) {
    int control = darwin_instance_control_socket(control_path, 0);
    if (control < 0) {
        fprintf(stderr, "vmia: connect to instance display %s: %s\n", control_path, strerror(errno));
        return 1;
    }
    CocoaDisplay *display = cocoa_display_create(dump_png);
    if (!display) {
        close(control);
        fputs("vmia: create instance display failed\n", stderr);
        return 1;
    }
    InstanceDisplay viewer = {.display = display, .hal = cocoa_display_hal(display), .control = control};
    HostDisplayCallbacks callbacks = {
        .ctx = &viewer,
        .on_close = instance_display_close,
        .on_pointer_motion = instance_display_motion,
        .on_pointer_button = instance_display_button,
        .on_pointer_axis = instance_display_axis,
        .on_scroll_precise = instance_display_scroll_precise,
        .on_gesture = instance_display_gesture,
        .on_consumer_key = instance_display_consumer_key,
        .on_configure = instance_display_configure,
        .on_clipboard_changed = instance_display_clipboard_changed,
        .on_key = instance_display_key,
        .on_focus = instance_display_focus,
    };
    cocoa_display_set_callbacks(display, &callbacks);
    pthread_t thread;
    int error = pthread_create(&thread, NULL, instance_display_run, &viewer);
    if (!error) {
        cocoa_display_run(display);
        atomic_store(&viewer.closed, 1);
        pthread_join(thread, NULL);
        if (viewer.pointer_buttons) darwin_instance_pointer(control, viewer.pointer_x, viewer.pointer_y, 0);
        if (viewer.key_mods || viewer.keys[0] || viewer.keys[1] || viewer.keys[2] ||
            viewer.keys[3] || viewer.keys[4] || viewer.keys[5]) darwin_instance_keyboard(control, 0);
        error = viewer.pointer_error ? viewer.pointer_error : viewer.error;
    }
    cocoa_display_destroy(display);
    close(control);
    if (error) {
        fprintf(stderr, "vmia: instance display: %s\n", strerror(error));
        return 1;
    }
    return 0;
}
