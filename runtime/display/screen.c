#include "screen.h"

#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/instance/screen.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { REFRESH_MS = 16 };

struct DisplayScreen {
    struct Instance *instance;
    HostDisplayHal hal;
    HostDisplayCallbacks next;
    uint32_t width, height, line_length;
    int64_t handle;
    uint64_t size;
    const unsigned char *pixels; // a view of the framebuffer's pixels
    unsigned char *last;         // the framebuffer's bytes as last presented
    unsigned char *shown;        // what the window shows: those, in the HAL's order
    int presented;
    int down;                    // the left button is down over the window: one finger
    double x, y;                 // the pointer, in the window's pixels
};

DisplayScreen *display_screen_create(struct Instance *instance, const HostDisplayHal *hal, char *why, size_t why_size) {
    uint32_t width, height;
    if (!kernel_screen_present(instance, &width, &height)) {
        snprintf(why, why_size, "the instance has no screen");
        return NULL;
    }
    DisplayScreen *screen = calloc(1, sizeof(*screen));
    if (!screen) {
        snprintf(why, why_size, "out of memory for the screen");
        return NULL;
    }
    screen->instance = instance;
    screen->hal = *hal;
    screen->width = width;
    screen->height = height;
    int error = kernel_screen_pixels(instance, &screen->handle, &screen->size, &screen->line_length);
    if (!error) {
        screen->pixels = host_memory_map(screen->handle, screen->size);
        screen->shown = malloc((size_t)screen->line_length * height);
        screen->last = malloc((size_t)screen->line_length * height);
    }
    if (error || !screen->pixels || !screen->shown || !screen->last) {
        snprintf(why, why_size, "cannot see the framebuffer's pixels (%d)", error);
        display_screen_destroy(screen);
        return NULL;
    }
    // A window of the framebuffer's size, decorated as the host's windows are: the screen of a
    // device, not a desktop's.
    HostWindowPolicy policy = {.limits = {.min_width = (int32_t)width, .min_height = (int32_t)height,
                                          .max_width = (int32_t)width, .max_height = (int32_t)height}};
    if (screen->hal.win_create &&
        screen->hal.win_create(screen->hal.ctx, DISPLAY_SCREEN_WINDOW, (int32_t)width, (int32_t)height, "VMIA screen", 0,
                               (HostPopupPlacement){0}, policy)) {
        snprintf(why, why_size, "cannot make the screen's window");
        display_screen_destroy(screen);
        return NULL;
    }
    return screen;
}

void display_screen_destroy(DisplayScreen *screen) {
    if (!screen) return;
    if (screen->presented && screen->hal.win_destroy) screen->hal.win_destroy(screen->hal.ctx, DISPLAY_SCREEN_WINDOW);
    if (screen->pixels) host_memory_unmap((void *)screen->pixels, screen->size);
    free(screen->shown);
    free(screen->last);
    free(screen);
}

int display_screen_refresh(DisplayScreen *screen) {
    size_t bytes = (size_t)screen->line_length * screen->height;
    host_memory_fetch(screen->handle, 0, bytes); // what the guest wrote through its mappings (wasm)
    if (screen->presented && !memcmp(screen->last, screen->pixels, bytes)) return REFRESH_MS;
    // A copy, so that the window keeps a whole frame while the guest writes the next one, in the
    // HAL's order: the framebuffer's R, G, B, X become B, G, R, X. The comparison above is with the
    // framebuffer's own bytes, kept beside it.
    memcpy(screen->last, screen->pixels, bytes);
    for (size_t at = 0; at < bytes; at += 4) {
        screen->shown[at] = screen->pixels[at + 2];
        screen->shown[at + 1] = screen->pixels[at + 1];
        screen->shown[at + 2] = screen->pixels[at];
        screen->shown[at + 3] = 0xff;
    }
    screen->presented = 1;
    if (screen->hal.win_present_argb)
        screen->hal.win_present_argb(screen->hal.ctx, DISPLAY_SCREEN_WINDOW, screen->shown, (int32_t)screen->width,
                                     (int32_t)screen->height, (int32_t)screen->line_length, 1, 0);
    return REFRESH_MS;
}

// ---- Input --------------------------------------------------------------------------------------

static void report(DisplayScreen *screen) {
    KernelTouchPoint point = {(int32_t)screen->x, (int32_t)screen->y};
    (void)kernel_touch_report(screen->instance, &point, screen->down ? 1 : 0);
}

static void on_motion(void *ctx, uint32_t win, double x, double y, uint32_t time) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW) {
        if (screen->next.on_pointer_motion) screen->next.on_pointer_motion(screen->next.ctx, win, x, y, time);
        return;
    }
    screen->x = x;
    screen->y = y;
    if (screen->down) report(screen);
}

static void on_button(void *ctx, uint32_t win, uint32_t button, uint32_t pressed, uint32_t time) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW) {
        if (screen->next.on_pointer_button) screen->next.on_pointer_button(screen->next.ctx, win, button, pressed, time);
        return;
    }
    if (button != DISPLAY_BTN_LEFT || screen->down == (pressed != 0)) return;
    screen->down = pressed != 0;
    report(screen);
}

// A finger that leaves the screen is lifted.
static void on_leave(void *ctx, uint32_t win) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW) {
        if (screen->next.on_pointer_leave) screen->next.on_pointer_leave(screen->next.ctx, win);
        return;
    }
    if (!screen->down) return;
    screen->down = 0;
    report(screen);
}

static void on_axis(void *ctx, uint32_t win, uint32_t axis, double value, uint32_t time) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW && screen->next.on_pointer_axis)
        screen->next.on_pointer_axis(screen->next.ctx, win, axis, value, time);
}

static void on_key(void *ctx, uint32_t win, uint32_t key, uint32_t pressed, uint32_t depressed, uint32_t latched,
                   uint32_t locked, uint32_t time) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW && screen->next.on_key)
        screen->next.on_key(screen->next.ctx, win, key, pressed, depressed, latched, locked, time);
}

static void on_ime_preedit(void *ctx, uint32_t win, const char *text, int32_t begin, int32_t end) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW && screen->next.on_ime_preedit)
        screen->next.on_ime_preedit(screen->next.ctx, win, text, begin, end);
}

static void on_ime_commit(void *ctx, uint32_t win, const char *text) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW && screen->next.on_ime_commit) screen->next.on_ime_commit(screen->next.ctx, win, text);
}

static void on_focus(void *ctx, uint32_t win, int focused) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW && screen->next.on_focus) screen->next.on_focus(screen->next.ctx, win, focused);
}

static void on_minimized(void *ctx, uint32_t win, int minimized) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW && screen->next.on_minimized)
        screen->next.on_minimized(screen->next.ctx, win, minimized);
}

static void on_configure(void *ctx, uint32_t win, int32_t width, int32_t height, int maximized, int resizing) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW && screen->next.on_configure)
        screen->next.on_configure(screen->next.ctx, win, width, height, maximized, resizing);
}

// Closing the screen's window does not end the guest: the window is the device's screen.
static void on_close(void *ctx, uint32_t win) {
    DisplayScreen *screen = ctx;
    if (win != DISPLAY_SCREEN_WINDOW && screen->next.on_close) screen->next.on_close(screen->next.ctx, win);
}

static void on_clipboard_changed(void *ctx) {
    DisplayScreen *screen = ctx;
    if (screen->next.on_clipboard_changed) screen->next.on_clipboard_changed(screen->next.ctx);
}

void display_screen_callbacks(DisplayScreen *screen, const HostDisplayCallbacks *next, HostDisplayCallbacks *out) {
    screen->next = next ? *next : (HostDisplayCallbacks){0};
    *out = (HostDisplayCallbacks){
        .ctx = screen,
        .on_pointer_motion = on_motion,
        .on_pointer_button = on_button,
        .on_pointer_axis = on_axis,
        .on_pointer_leave = on_leave,
        .on_key = on_key,
        .on_ime_preedit = on_ime_preedit,
        .on_ime_commit = on_ime_commit,
        .on_focus = on_focus,
        .on_minimized = on_minimized,
        .on_configure = on_configure,
        .on_close = on_close,
        .on_clipboard_changed = on_clipboard_changed,
    };
    // Precise scrolling, gestures and consumer keys are not forwarded: the Wayland compositor takes
    // none of them (wayland_compositor_callbacks), and the screen has no use for them.
}
