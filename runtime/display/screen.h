#ifndef ELF_RUNTIME_DISPLAY_SCREEN_H
#define ELF_RUNTIME_DISPLAY_SCREEN_H

// The instance's screen on a host's display (refactor/40-display.md, section 8): the framebuffer
// /dev/fb0 (core/instance/screen.h) shown in a window of its own, and the pointer over that window
// reported to the touchscreen /dev/input/event0 as one finger, down while the left button is. Every
// host's runner uses it with its own HostDisplayHal; the Linux semantics of both devices are core's.
//
// Like a display controller scanning out a firmware framebuffer, nothing tells it when the guest
// wrote the pixels: display_screen_refresh looks at them as often as the runner calls it, and
// presents a frame when they changed.

#include "display_hal.h"

#include <stdint.h>

struct Instance;

// The window id the screen's window has, above any the Wayland compositor gives its surfaces.
#define DISPLAY_SCREEN_WINDOW UINT32_C(0x7fff0001)

typedef struct DisplayScreen DisplayScreen;

// The screen of `instance` in a window of `hal`, or NULL with `why` when the instance has none
// (kernel_screen_create) or the window cannot be made.
DisplayScreen *display_screen_create(struct Instance *instance, const HostDisplayHal *hal, char *why, size_t why_size);
void display_screen_destroy(DisplayScreen *screen);

// Presents the framebuffer when its pixels changed since the last frame presented. Returns the
// milliseconds until it should be called again.
int display_screen_refresh(DisplayScreen *screen);

// The callbacks a HAL calls (*out): its events of the screen's window go to the touchscreen, the
// others to `next` (the Wayland compositor's, or none).
void display_screen_callbacks(DisplayScreen *screen, const HostDisplayCallbacks *next, HostDisplayCallbacks *out);

#endif
