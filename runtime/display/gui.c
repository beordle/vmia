#include "gui.h"

#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/instance/screen.h"
#include "core/linux_errno.h"
#include "screen.h"
#include "x11.h"

#include <stdio.h>
#include <stdlib.h>

struct DisplayGui {
    WaylandKernel *wk;     // NULL with wayland=off
    DisplayScreen *screen; // NULL without a screen
    HostDisplayCallbacks wayland, x11; // what each display server takes: nothing of one that is not there
    // The finger that is the pointer on a window not the screen's (display_gui_callbacks).
    int emulating;
    uint32_t emulated;
};

// The Wayland display's place in the guest: RUN_DISPLAY_RUNTIME_DIR/RUN_DISPLAY_WAYLAND, made anew.
static int wayland_place(struct KernelFiles *names, char *why, size_t why_size) {
    KernelPath path;
    int error = kernel_path_resolve(names, KERNEL_AT_FDCWD, RUN_DISPLAY_RUNTIME_DIR, KERNEL_PATH_ENTRY, &path);
    if (!error) {
        error = kernel_files_mkdir(&path, 0700, 0);
        kernel_path_release(&path);
    }
    if (error && error != -LINUX_EEXIST) {
        snprintf(why, why_size, "cannot make %s for --gui (%d; wayland=off serves no Wayland display)",
                 RUN_DISPLAY_RUNTIME_DIR, error);
        return error;
    }
    if (!kernel_path_resolve(names, KERNEL_AT_FDCWD, RUN_DISPLAY_RUNTIME_DIR "/" RUN_DISPLAY_WAYLAND,
                             KERNEL_PATH_ENTRY, &path)) {
        if (path.mount && path.mount->ops && path.mount->ops->unlink)
            path.mount->ops->unlink(path.mount->fs, path.node, path.rest, 0);
        kernel_path_release(&path);
    }
    return 0;
}

DisplayGui *display_gui_create(const RunGui *settings, struct Instance *instance, struct KernelFiles *names,
                               const HostDisplayHal *hal, int debug, char *why, size_t why_size) {
    DisplayGui *gui = calloc(1, sizeof(*gui));
    if (!gui) {
        snprintf(why, why_size, "out of memory for --gui");
        return NULL;
    }
    if (settings->wayland) {
        if (wayland_place(names, why, why_size)) {
            free(gui);
            return NULL;
        }
        int error = 0;
        WaylandOptions options = {.debug = debug};
        gui->wk = wayland_kernel_create(instance, names, RUN_DISPLAY_RUNTIME_DIR "/" RUN_DISPLAY_WAYLAND, hal,
                                        &options, &error);
        if (!gui->wk) {
            snprintf(why, why_size, "cannot create Wayland compositor (%d)", error);
            free(gui);
            return NULL;
        }
        wayland_compositor_callbacks(wayland_kernel_compositor(gui->wk), &gui->wayland);
    }
    if (settings->screen_width) {
        // The screen is the instance's, there before its first program runs (core/instance/screen.h).
        int error = kernel_screen_present(instance, NULL, NULL)
                        ? 0
                        : kernel_screen_create(instance, settings->screen_width, settings->screen_height);
        if (error) {
            snprintf(why, why_size, "cannot make the instance's screen (%d)", error);
            display_gui_destroy(gui);
            return NULL;
        }
        gui->screen = display_screen_create(instance, hal, why, why_size);
        if (!gui->screen) {
            display_gui_destroy(gui);
            return NULL;
        }
    }
    return gui;
}

void display_gui_destroy(DisplayGui *gui) {
    if (!gui) return;
    if (gui->wk) wayland_kernel_destroy(gui->wk);
    if (gui->screen) display_screen_destroy(gui->screen);
    free(gui);
}

int display_gui_dispatch(DisplayGui *gui, int *moved) {
    *moved = 0;
    int ms = gui->wk ? wayland_kernel_dispatch(gui->wk, moved) : -1;
    if (gui->screen) {
        int refresh = display_screen_refresh(gui->screen);
        if (ms < 0 || refresh < ms) ms = refresh;
    }
    return ms;
}

WaylandKernel *display_gui_wayland(DisplayGui *gui) { return gui ? gui->wk : NULL; }

void display_gui_set_x11(DisplayGui *gui, const HostDisplayCallbacks *x11) { gui->x11 = *x11; }

// ---- Input --------------------------------------------------------------------------------------

#define TO_SCREEN(gui, win) ((gui)->screen && (win) == DISPLAY_SCREEN_WINDOW)

// The display server whose window it is.
static const HostDisplayCallbacks *server_of(const DisplayGui *gui, uint32_t win) {
    return win & X11_WIN_ID_FLAG ? &gui->x11 : &gui->wayland;
}

#define CALL(server, name, ...)                            \
    do {                                                   \
        const HostDisplayCallbacks *to = (server);         \
        if (to->name) to->name(to->ctx, __VA_ARGS__);      \
    } while (0)
// To the server of `win`, which the callback that says this was given; and what is no window's, to both.
#define FORWARD(gui, name, ...) CALL(server_of(gui, win), name, __VA_ARGS__)
#define FORWARD_BOTH(gui, name, ...)                       \
    do {                                                   \
        CALL(&(gui)->wayland, name, __VA_ARGS__);          \
        CALL(&(gui)->x11, name, __VA_ARGS__);              \
    } while (0)

static void on_motion(void *ctx, uint32_t win, double x, double y, uint32_t time) {
    DisplayGui *gui = ctx;
    if (TO_SCREEN(gui, win)) display_screen_motion(gui->screen, x, y);
    else FORWARD(gui, on_pointer_motion, win, x, y, time);
}

static void on_relative(void *ctx, uint32_t win, double dx, double dy, uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_pointer_relative, win, dx, dy, time);
}

static void on_locked(void *ctx, uint32_t win, int held) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_pointer_locked, win, held);
}

static void on_button(void *ctx, uint32_t win, uint32_t button, uint32_t pressed, uint32_t time) {
    DisplayGui *gui = ctx;
    if (TO_SCREEN(gui, win)) display_screen_button(gui->screen, button, pressed != 0);
    else FORWARD(gui, on_pointer_button, win, button, pressed, time);
}

static void on_leave(void *ctx, uint32_t win) {
    DisplayGui *gui = ctx;
    if (TO_SCREEN(gui, win)) display_screen_leave(gui->screen);
    else FORWARD(gui, on_pointer_leave, win);
}

static void on_touch(void *ctx, uint32_t win, uint32_t id, uint32_t phase, double x, double y, uint32_t time) {
    DisplayGui *gui = ctx;
    if (TO_SCREEN(gui, win)) {
        display_screen_touch(gui->screen, id, phase, x, y);
        return;
    }
    if (server_of(gui, win)->on_touch) {
        FORWARD(gui, on_touch, win, id, phase, x, y, time);
        return;
    }
    // The pointer, for the first finger down while no other is.
    if (phase == DISPLAY_TOUCH_DOWN && !gui->emulating) {
        gui->emulating = 1;
        gui->emulated = id;
        FORWARD(gui, on_pointer_motion, win, x, y, time);
        FORWARD(gui, on_pointer_button, win, DISPLAY_BTN_LEFT, 1, time);
        return;
    }
    if (!gui->emulating || gui->emulated != id) return;
    if (phase == DISPLAY_TOUCH_MOTION) {
        FORWARD(gui, on_pointer_motion, win, x, y, time);
        return;
    }
    if (phase == DISPLAY_TOUCH_DOWN) return;
    gui->emulating = 0;
    FORWARD(gui, on_pointer_button, win, DISPLAY_BTN_LEFT, 0, time);
}

static void on_axis(void *ctx, uint32_t win, uint32_t axis, double value, uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_pointer_axis, win, axis, value, time);
}

static void on_scroll_precise(void *ctx, uint32_t win, double dx, double dy, uint32_t phase, uint32_t momentum,
                              int precise, uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_scroll_precise, win, dx, dy, phase, momentum, precise, time);
}

static void on_gesture(void *ctx, uint32_t win, uint32_t kind, double value, uint32_t mask, uint32_t phase,
                       uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_gesture, win, kind, value, mask, phase, time);
}

static void on_consumer_key(void *ctx, uint32_t win, uint16_t page, uint16_t usage, uint32_t pressed, uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_consumer_key, win, page, usage, pressed, time);
}

static void on_key(void *ctx, uint32_t win, uint32_t key, uint32_t pressed, uint32_t depressed, uint32_t latched,
                   uint32_t locked, uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_key, win, key, pressed, depressed, latched, locked, time);
}

static void on_ime_preedit(void *ctx, uint32_t win, const char *text, int32_t begin, int32_t end) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_ime_preedit, win, text, begin, end);
}

static void on_ime_commit(void *ctx, uint32_t win, const char *text) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_ime_commit, win, text);
}

static void on_focus(void *ctx, uint32_t win, int focused) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_focus, win, focused);
}

static void on_minimized(void *ctx, uint32_t win, int minimized) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_minimized, win, minimized);
}

static void on_configure(void *ctx, uint32_t win, int32_t width, int32_t height, int maximized, int resizing) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_configure, win, width, height, maximized, resizing);
}

// Closing the screen's window does not end the guest: the window is the device's screen.
static void on_close(void *ctx, uint32_t win) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_close, win);
}

// A server that knows no phases takes it as a wheel's.
static void on_scroll_phase(void *ctx, uint32_t win, double dx, double dy, uint32_t phase, uint32_t momentum,
                            uint32_t time) {
    DisplayGui *gui = ctx;
    if (TO_SCREEN(gui, win)) return;
    if (server_of(gui, win)->on_scroll_phase) {
        FORWARD(gui, on_scroll_phase, win, dx, dy, phase, momentum, time);
        return;
    }
    if (dy != 0.0) FORWARD(gui, on_pointer_axis, win, DISPLAY_AXIS_VERTICAL, dy, time);
    if (dx != 0.0) FORWARD(gui, on_pointer_axis, win, DISPLAY_AXIS_HORIZONTAL, dx, time);
}

static void on_magnify(void *ctx, uint32_t win, double magnification, uint32_t phase, uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_gesture_magnify, win, magnification, phase, time);
}

static void on_rotate(void *ctx, uint32_t win, double rotation, uint32_t phase, uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_gesture_rotate, win, rotation, phase, time);
}

static void on_smart_magnify(void *ctx, uint32_t win, uint32_t time) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_gesture_smart_magnify, win, time);
}

static void on_drop_files(void *ctx, uint32_t win, double x, double y, const char *uri_list) {
    DisplayGui *gui = ctx;
    if (!TO_SCREEN(gui, win)) FORWARD(gui, on_drop_files, win, x, y, uri_list);
}

static void on_clipboard_changed(void *ctx) {
    DisplayGui *gui = ctx;
    if (gui->wayland.on_clipboard_changed) gui->wayland.on_clipboard_changed(gui->wayland.ctx);
    if (gui->x11.on_clipboard_changed) gui->x11.on_clipboard_changed(gui->x11.ctx);
}

static void on_scale_changed(void *ctx, int32_t scale, int32_t width, int32_t height) {
    DisplayGui *gui = ctx;
    FORWARD_BOTH(gui, on_scale_changed, scale, width, height);
}

static void on_webview_event(void *ctx, const char *json, size_t length) {
    DisplayGui *gui = ctx;
    FORWARD_BOTH(gui, on_webview_event, json, length);
}

// Every one the contract has (display_hal.h; tests/core/test_gui.c checks it).
void display_gui_callbacks(DisplayGui *gui, HostDisplayCallbacks *out) {
    *out = (HostDisplayCallbacks){
        .ctx = gui,
        .on_pointer_motion = on_motion,
        .on_pointer_relative = on_relative,
        .on_pointer_locked = on_locked,
        .on_pointer_button = on_button,
        .on_pointer_axis = on_axis,
        .on_scroll_precise = on_scroll_precise,
        .on_gesture = on_gesture,
        .on_consumer_key = on_consumer_key,
        .on_pointer_leave = on_leave,
        .on_touch = on_touch,
        .on_key = on_key,
        .on_ime_preedit = on_ime_preedit,
        .on_ime_commit = on_ime_commit,
        .on_focus = on_focus,
        .on_minimized = on_minimized,
        .on_configure = on_configure,
        .on_close = on_close,
        .on_clipboard_changed = on_clipboard_changed,
        .on_scroll_phase = on_scroll_phase,
        .on_gesture_magnify = on_magnify,
        .on_gesture_rotate = on_rotate,
        .on_gesture_smart_magnify = on_smart_magnify,
        .on_drop_files = on_drop_files,
        .on_scale_changed = on_scale_changed,
        .on_webview_event = on_webview_event,
    };
}
