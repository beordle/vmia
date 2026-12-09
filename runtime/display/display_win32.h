#ifndef ELF_RUNTIME_DISPLAY_WIN32_H
#define ELF_RUNTIME_DISPLAY_WIN32_H

// Windows HostDisplayHal using user32.dll + gdi32.dll loaded dynamically (zero extra link libs).

#include "display_hal.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct Win32Display Win32Display;

Win32Display *win32_display_create(char *why, size_t why_size);
void win32_display_set_callbacks(Win32Display *d, const HostDisplayCallbacks *cb);
HostDisplayHal win32_display_hal(Win32Display *d);
// Drains pending Win32 messages on the display thread.
void win32_display_poll(Win32Display *d);
void win32_display_destroy(Win32Display *d);

#ifdef __cplusplus
}
#endif

#endif
