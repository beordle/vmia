#ifndef ELF_RUNTIME_DISPLAY_HEADLESS_H
#define ELF_RUNTIME_DISPLAY_HEADLESS_H

// OS-independent offscreen HostDisplayHal (--gui=headless / --gui=headless-once).
// Verifies the full Wayland compositor + wl_shm + xdg_toplevel pipeline on any host without
// requiring an interactive window server.

#include "display_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct HeadlessDisplay HeadlessDisplay;

HeadlessDisplay *headless_display_create(int auto_close_after_frame);
void headless_display_set_callbacks(HeadlessDisplay *d, const HostDisplayCallbacks *cb);
HostDisplayHal headless_display_hal(HeadlessDisplay *d);
void headless_display_destroy(HeadlessDisplay *d);

#ifdef __cplusplus
}
#endif

#endif
