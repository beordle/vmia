#ifndef ELF_RUNTIME_WINDOWS_AUDIO_DEVICES_H
#define ELF_RUNTIME_WINDOWS_AUDIO_DEVICES_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>

enum { WINDOWS_AUDIO_DEVICE_ID = 192 };

// Resolve an ID from `audio devices` (or "default") against the current WinMM inventory.
bool windows_audio_resolve_device(bool input, const char *id, UINT *index);
int windows_audio_list_devices(void);

#endif
