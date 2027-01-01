// The router of the host's input (display/gui.h): every callback a display may call is there, and goes to
// the display server whose window it is about, or to the instance's screen. The servers are this file's.
#include "display/gui.c" // NOLINT(bugprone-suspicious-include): its routing is tested with no instance

#include "check.h"

#include <string.h>

// What display_gui_create has of its parts, which this test makes none of.
WaylandKernel *wayland_kernel_create(struct Instance *instance, struct KernelFiles *names, const char *path,
                                     const HostDisplayHal *hal, const WaylandOptions *options, int *error) {
    (void)instance, (void)names, (void)path, (void)hal, (void)options, (void)error;
    return NULL;
}
WaylandCompositor *wayland_kernel_compositor(WaylandKernel *self) { return (void)self, NULL; }
int wayland_kernel_dispatch(WaylandKernel *self, int *moved) { return (void)self, (void)moved, -1; }
void wayland_kernel_destroy(WaylandKernel *self) { (void)self; }
void wayland_compositor_callbacks(WaylandCompositor *comp, HostDisplayCallbacks *out) { (void)comp, (void)out; }
DisplayScreen *display_screen_create(struct Instance *instance, const HostDisplayHal *hal, char *why, size_t why_size) {
    return (void)instance, (void)hal, (void)why, (void)why_size, NULL;
}
void display_screen_destroy(DisplayScreen *screen) { (void)screen; }
int display_screen_refresh(DisplayScreen *screen) { return (void)screen, 0; }

static int screen_calls;
void display_screen_motion(DisplayScreen *screen, double x, double y) { (void)screen, (void)x, (void)y, ++screen_calls; }
void display_screen_button(DisplayScreen *screen, uint32_t button, int pressed) {
    (void)screen, (void)button, (void)pressed, ++screen_calls;
}
void display_screen_leave(DisplayScreen *screen) { (void)screen, ++screen_calls; }
void display_screen_touch(DisplayScreen *screen, uint32_t touch_id, uint32_t phase, double x, double y) {
    (void)screen, (void)touch_id, (void)phase, (void)x, (void)y, ++screen_calls;
}

// A server: how often each of its callbacks was called, by the field's place in HostDisplayCallbacks.
enum { FIELDS = sizeof(HostDisplayCallbacks) / sizeof(void (*)(void)) };
typedef struct {
    int calls[FIELDS];
} Server;
#define FIELD(name) (offsetof(HostDisplayCallbacks, name) / sizeof(void (*)(void)))

// Each callback: its name, and its parameters after the context.
#define CALLBACKS(EACH)                                                                                  \
    EACH(on_pointer_motion, (uint32_t, double, double, uint32_t), (win, 1, 2, 3))                        \
    EACH(on_pointer_relative, (uint32_t, double, double, uint32_t), (win, 1, 2, 3))                      \
    EACH(on_pointer_locked, (uint32_t, int), (win, 1))                                                   \
    EACH(on_pointer_button, (uint32_t, uint32_t, uint32_t, uint32_t), (win, 1, 1, 3))                    \
    EACH(on_pointer_axis, (uint32_t, uint32_t, double, uint32_t), (win, 0, 1, 3))                        \
    EACH(on_scroll_precise, (uint32_t, double, double, uint32_t, uint32_t, int, uint32_t), (win, 1, 2, 0, 0, 1, 3)) \
    EACH(on_gesture, (uint32_t, uint32_t, double, uint32_t, uint32_t, uint32_t), (win, 1, 1, 0, 0, 3))   \
    EACH(on_consumer_key, (uint32_t, uint16_t, uint16_t, uint32_t, uint32_t), (win, 1, 1, 1, 3))         \
    EACH(on_pointer_leave, (uint32_t), (win))                                                            \
    EACH(on_touch, (uint32_t, uint32_t, uint32_t, double, double, uint32_t), (win, 1, 0, 1, 2, 3))       \
    EACH(on_key, (uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t, uint32_t), (win, 1, 1, 0, 0, 0, 3)) \
    EACH(on_ime_preedit, (uint32_t, const char *, int32_t, int32_t), (win, "a", 0, 1))                   \
    EACH(on_ime_commit, (uint32_t, const char *), (win, "a"))                                            \
    EACH(on_focus, (uint32_t, int), (win, 1))                                                            \
    EACH(on_minimized, (uint32_t, int), (win, 1))                                                        \
    EACH(on_configure, (uint32_t, int32_t, int32_t, int, int), (win, 1, 2, 0, 0))                        \
    EACH(on_close, (uint32_t), (win))                                                                    \
    EACH(on_scroll_phase, (uint32_t, double, double, uint32_t, uint32_t, uint32_t), (win, 1, 2, 0, 0, 3)) \
    EACH(on_gesture_magnify, (uint32_t, double, uint32_t, uint32_t), (win, 1, 0, 3))                     \
    EACH(on_gesture_rotate, (uint32_t, double, uint32_t, uint32_t), (win, 1, 0, 3))                      \
    EACH(on_gesture_smart_magnify, (uint32_t, uint32_t), (win, 3))                                       \
    EACH(on_drop_files, (uint32_t, double, double, const char *), (win, 1, 2, "file:///a"))
#define CALLBACKS_OF_BOTH(EACH)                                                                          \
    EACH(on_scale_changed, (int32_t, int32_t, int32_t), (2, 3, 4))                                       \
    EACH(on_webview_event, (const char *, size_t), ("{}", 2))

#define UNWRAP(...) __VA_ARGS__
// A callback that counts: what it is given beside the context is not looked at.
#define COUNTER(name, types, values) \
    static void count_##name(void *ctx, UNWRAP types) { ((Server *)ctx)->calls[FIELD(name)]++; }
#if defined(__clang__)
#pragma clang diagnostic ignored "-Wc2x-extensions" // parameters with no name
#endif
CALLBACKS(COUNTER)
CALLBACKS_OF_BOTH(COUNTER)
static void count_clipboard(void *ctx) { ((Server *)ctx)->calls[FIELD(on_clipboard_changed)]++; }

#define SET(name, types, values) .name = count_##name,
static HostDisplayCallbacks server_callbacks(Server *server) {
    return (HostDisplayCallbacks){.ctx = server, CALLBACKS(SET) CALLBACKS_OF_BOTH(SET)
                                  .on_clipboard_changed = count_clipboard};
}

static int total(const Server *server) {
    int calls = 0;
    for (size_t i = 0; i < FIELDS; ++i) calls += server->calls[i];
    return calls;
}

int main(void) {
    Server wayland = {{0}}, x11 = {{0}};
    DisplayGui gui = {.wayland = server_callbacks(&wayland), .screen = (DisplayScreen *)&wayland};
    HostDisplayCallbacks to_x11 = server_callbacks(&x11), callbacks;
    display_gui_set_x11(&gui, &to_x11);
    display_gui_callbacks(&gui, &callbacks);

    // Every field of the contract, whatever it grows by.
    void (*fields[FIELDS])(void);
    memcpy(fields, &callbacks, sizeof(callbacks));
    for (size_t i = 0; i < FIELDS; ++i) {
        if (!fields[i]) fprintf(stderr, "field %zu of HostDisplayCallbacks goes nowhere\n", i);
        CHECK(fields[i] != NULL);
    }

    int tried = 0;
#define ROUTE(name, types, values)                        \
    callbacks.name(callbacks.ctx, UNWRAP values);         \
    CHECK_EQ(to->calls[FIELD(name)], 1);                  \
    ++tried;
    for (int i = 0; i < 2; ++i) {
        const uint32_t win = i ? X11_WIN_ID_FLAG | 1u : 1u;
        const Server *to = i ? &x11 : &wayland;
        CALLBACKS(ROUTE)
        CHECK_EQ(total(to), tried);
        CHECK_EQ(total(i ? &wayland : &x11), i ? tried : 0);
        if (!i) tried = 0;
    }
    callbacks.on_scale_changed(callbacks.ctx, 1, 2, 3);
    callbacks.on_webview_event(callbacks.ctx, "{}", 2);
    callbacks.on_clipboard_changed(callbacks.ctx);
    CHECK_EQ(total(&wayland), tried + 3);
    CHECK_EQ(total(&x11), tried + 3);
    CHECK_EQ(tried + 3 + 1, FIELDS); // and the context: no callback is missing above

    // The instance's screen's window is neither's.
    CHECK_EQ(screen_calls, 0);
    const uint32_t win = DISPLAY_SCREEN_WINDOW;
#define TO_THE_SCREEN(name, types, values) callbacks.name(callbacks.ctx, UNWRAP values);
    CALLBACKS(TO_THE_SCREEN)
    CHECK_EQ(screen_calls, 4); // motion, button, leave, touch
    CHECK_EQ(total(&wayland), tried + 3);

    // A server that takes no fingers and knows no phases: a pointer, and a wheel.
    wayland = (Server){{0}};
    gui.wayland.on_touch = NULL;
    gui.wayland.on_scroll_phase = NULL;
    callbacks.on_touch(callbacks.ctx, 1, 7, DISPLAY_TOUCH_DOWN, 1, 2, 3);
    callbacks.on_touch(callbacks.ctx, 1, 8, DISPLAY_TOUCH_DOWN, 1, 2, 3);
    callbacks.on_touch(callbacks.ctx, 1, 7, DISPLAY_TOUCH_UP, 1, 2, 3);
    CHECK_EQ(wayland.calls[FIELD(on_pointer_motion)], 1);
    CHECK_EQ(wayland.calls[FIELD(on_pointer_button)], 2);
    callbacks.on_scroll_phase(callbacks.ctx, 1, 1, 2, 0, 0, 3);
    CHECK_EQ(wayland.calls[FIELD(on_pointer_axis)], 2);

    // Without an X11 server its windows are nobody's.
    gui.x11 = (HostDisplayCallbacks){0};
    callbacks.on_focus(callbacks.ctx, X11_WIN_ID_FLAG | 1u, 1);
    CHECK_EQ(wayland.calls[FIELD(on_focus)], 0);
    return check_result();
}
