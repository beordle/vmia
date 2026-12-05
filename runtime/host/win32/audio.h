#ifndef ELF_RUNTIME_WINDOWS_AUDIO_H
#define ELF_RUNTIME_WINDOWS_AUDIO_H

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdbool.h>

struct Instance;

// Bridges the instance's PulseAudio PCM FIFOs to the default WinMM endpoints.
// Runs in the launcher so a worker never needs access to host audio devices.
DWORD windows_audio_start(struct Instance *instance, int stats);
// Switches the launcher's endpoints once the audio thread has applied the change.
int windows_audio_set_attached(bool attached);
int windows_audio_select(bool input, const char *id);
void windows_audio_stop(void);

#endif
