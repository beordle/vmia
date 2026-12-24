#ifndef ELF_RUNTIME_DISPLAY_DARWIN_VIRTUAL_DISPLAY_H
#define ELF_RUNTIME_DISPLAY_DARWIN_VIRTUAL_DISPLAY_H

// Host-independent bridge between core/'s built-in virtual WindowServer
// (DarwinVirtualFrameSink + DarwinVirtualEvent queue) and runtime/display/'s
// HostDisplayHal + HostDisplayCallbacks (Cocoa, X11, Win32, WebAssembly Canvas,
// Headless).

#include "display_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

enum {
    DARWIN_VDISP_WIN_BASE = 0x40000000u,
    DARWIN_VDISP_WIN_PRIMARY = 0x40000001u,
};

// Attach the virtual WindowServer frame sink to a host display HAL.
// Any 32-bit BGRA/ARGB IOSurface presented by the virtual WindowServer or
// CARenderServer will create/resize DARWIN_VDISP_WIN_PRIMARY and present live.
void darwin_virtual_display_attach(const HostDisplayHal *hal);

// Detach the virtual WindowServer frame sink and destroy the virtual window if open.
void darwin_virtual_display_detach(void);

// Wrap an existing HostDisplayCallbacks (e.g. Wayland compositor's, or NULL) so that
// pointer/keyboard/focus/close events targeting virtual Darwin windows (>= DARWIN_VDISP_WIN_BASE)
// are pushed into the virtual WindowServer event queue, while all other window IDs forward to `inner`.
void darwin_virtual_display_wrap_callbacks(const HostDisplayCallbacks *inner, HostDisplayCallbacks *out);

// Translate a Linux evdev keycode (Wayland / X11 / Cocoa / Wasm HAL convention)
// to a macOS Carbon virtual keycode (HIToolbox kVK_*). Returns 0xff if unmapped.
uint32_t darwin_virtual_display_linux_key_to_macos(uint32_t linux_keycode);

#ifdef __cplusplus
}
#endif

#endif
