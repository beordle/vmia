#ifndef ELF_RUNTIME_DISPLAY_WASM_H
#define ELF_RUNTIME_DISPLAY_WASM_H

// The display of the WebAssembly host (refactor/40-display.md): windows and their pixels go to the
// embedder through imports of module "vmia" (display_*), which draws them where it likes (a page's
// canvas: runtime/embed/web/display.mjs); its input comes back through exports (vmia_display_*),
// which queue it for the compositor (wayland_compositor_callbacks) until the next step dispatches.

#include "display_hal.h"

HostDisplayHal wasm_display_hal(void);
// Where the exports send input from now on: the compositor's callbacks, or NULL for nowhere.
void wasm_display_attach(const HostDisplayCallbacks *callbacks);

#endif
