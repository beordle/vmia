#ifndef ELF_RUNTIME_WINDOWS_AUDIO_H
#define ELF_RUNTIME_WINDOWS_AUDIO_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

struct Instance;

// Bridges the instance's PulseAudio PCM FIFOs to the default WinMM endpoints.
// Runs in the launcher so a worker never needs access to host audio devices.
DWORD windows_audio_start(struct Instance *instance, int stats);
void windows_audio_stop(void);

#endif
