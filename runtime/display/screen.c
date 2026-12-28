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
    uint32_t width, height, line_length;
    int64_t handle;
    uint64_t size;
    const unsigned char *pixels; // a view of the framebuffer's pixels
    unsigned char *last;         // the framebuffer's bytes as last presented
    unsigned char *shown;        // what the window shows: those, in the HAL's order
    int presented;
    // The fingers, each in the slot it went down in: the host's touches by their ids, and the
    // pointer's (the left button down over the window).
    struct {
        int down, pointer;
        uint32_t id;
        double x, y;
    } fingers[KERNEL_TOUCH_SLOTS];
    double x, y; // the pointer, in the window's pixels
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
    // Skip scanning the fbdev backing buffer when no guest process has opened /dev/fb0
    // (e.g. Darwin guests present via IOSurface/scanout_present, never fbdev).
    if (screen->presented && !kernel_screen_fb_opened(screen->instance)) return 200;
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
    KernelTouchPoint points[KERNEL_TOUCH_SLOTS];
    for (unsigned slot = 0; slot < KERNEL_TOUCH_SLOTS; ++slot)
        points[slot] = (KernelTouchPoint){(int32_t)screen->fingers[slot].x, (int32_t)screen->fingers[slot].y,
                                          screen->fingers[slot].down != 0};
    (void)kernel_touch_report(screen->instance, points, KERNEL_TOUCH_SLOTS);
}

// The slot of the finger that is the pointer (`pointer`) or the touch `id`, or -1.
static int finger(const DisplayScreen *screen, int pointer, uint32_t id) {
    for (int slot = 0; slot < KERNEL_TOUCH_SLOTS; ++slot)
        if (screen->fingers[slot].down && screen->fingers[slot].pointer == pointer &&
            (pointer || screen->fingers[slot].id == id))
            return slot;
    return -1;
}

// A finger down in the first free slot; none when the screen has as many as it takes.
static void put_down(DisplayScreen *screen, int pointer, uint32_t id, double x, double y) {
    for (int slot = 0; slot < KERNEL_TOUCH_SLOTS; ++slot) {
        if (screen->fingers[slot].down) continue;
        screen->fingers[slot].down = 1;
        screen->fingers[slot].pointer = pointer;
        screen->fingers[slot].id = id;
        screen->fingers[slot].x = x;
        screen->fingers[slot].y = y;
        report(screen);
        return;
    }
}

static void lift(DisplayScreen *screen, int slot) {
    if (slot < 0) return;
    screen->fingers[slot].down = 0;
    report(screen);
}

void display_screen_motion(DisplayScreen *screen, double x, double y) {
    screen->x = x;
    screen->y = y;
    int slot = finger(screen, 1, 0);
    if (slot < 0) return;
    screen->fingers[slot].x = x;
    screen->fingers[slot].y = y;
    report(screen);
}

void display_screen_button(DisplayScreen *screen, uint32_t button, int pressed) {
    if (button != DISPLAY_BTN_LEFT) return;
    int slot = finger(screen, 1, 0);
    if (pressed && slot < 0) put_down(screen, 1, 0, screen->x, screen->y);
    if (!pressed) lift(screen, slot);
}

// The pointer's finger that leaves the screen is lifted.
void display_screen_leave(DisplayScreen *screen) { lift(screen, finger(screen, 1, 0)); }

void display_screen_touch(DisplayScreen *screen, uint32_t id, uint32_t phase, double x, double y) {
    int slot = finger(screen, 0, id);
    switch (phase) {
    case DISPLAY_TOUCH_DOWN:
        if (slot < 0) put_down(screen, 0, id, x, y);
        break;
    case DISPLAY_TOUCH_MOTION:
        if (slot < 0) break;
        screen->fingers[slot].x = x;
        screen->fingers[slot].y = y;
        report(screen);
        break;
    default: // up, or cancelled: a touchscreen's driver says both by the contact's going away
        lift(screen, slot);
        break;
    }
}
