#ifndef ELF_RUNTIME_HOST_WIN32_AUDIO_WINMM_H
#define ELF_RUNTIME_HOST_WIN32_AUDIO_WINMM_H

#include "core/host_audio.h"

#include <stddef.h>

typedef struct Win32Audio Win32Audio;

// Starts a Windows WinMM (winmm.dll) HostAudio backend for /dev/dsp (zero extra link deps).
Win32Audio *win32_audio_start(char *why, size_t why_cap);
void win32_audio_stop(Win32Audio *a);
const HostAudio *win32_audio_host(Win32Audio *a);

#endif
