#ifndef ELF_RUNTIME_DISPLAY_X11_H
#define ELF_RUNTIME_DISPLAY_X11_H

// Linux X11 HostDisplayHal loaded dynamically via dlopen("libX11.so.6") so static musl builds
// need no X11 link dependency.

#include "display_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct X11Display X11Display;

X11Display *x11_display_create(char *why, size_t why_size);
void x11_display_set_callbacks(X11Display *d, const HostDisplayCallbacks *cb);
HostDisplayHal x11_display_hal(X11Display *d);
// Drains pending X11 input/window events; call periodically from the compositor pump thread.
void x11_display_poll(X11Display *d);
void x11_display_destroy(X11Display *d);

#ifdef __cplusplus
}
#endif

#endif
