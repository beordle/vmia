#ifndef ELF_RUNTIME_DISPLAY_HEADLESS_H
#define ELF_RUNTIME_DISPLAY_HEADLESS_H

// OS-independent offscreen HostDisplayHal (--gui=headless / --gui=headless-once).
// Verifies the full Wayland compositor + wl_shm + xdg_toplevel pipeline on any host without
// requiring an interactive window server.

#include "display_hal.h"

#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HeadlessDisplay HeadlessDisplay;

HeadlessDisplay *headless_display_create(int auto_close_after_frame);
// --debug gui-dump-png=FILE: each frame presented is written to `png`, open for writing (display/png.h).
void headless_display_set_dump(HeadlessDisplay *d, FILE *png);
// --debug gui-tap=X,Y: once a window shows a frame that is not all black, the pointer clicks (left
// button down and up) at X,Y of it, as a user's click comes from a window system. 0, or -1 for a
// setting that is not two numbers.
int headless_display_set_tap(HeadlessDisplay *d, const char *at);
void headless_display_set_callbacks(HeadlessDisplay *d, const HostDisplayCallbacks *cb);
HostDisplayHal headless_display_hal(HeadlessDisplay *d);
void headless_display_destroy(HeadlessDisplay *d);

#ifdef __cplusplus
}
#endif

#endif
