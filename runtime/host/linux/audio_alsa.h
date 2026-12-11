#ifndef ELF_RUNTIME_HOST_LINUX_AUDIO_ALSA_H
#define ELF_RUNTIME_HOST_LINUX_AUDIO_ALSA_H

#include "core/host_audio.h"

#include <stddef.h>

typedef struct LinuxAudio LinuxAudio;

// Starts a Linux host audio backend via dlopen (ALSA libasound.so.2, or PulseAudio libpulse-simple.so.0).
LinuxAudio *linux_audio_start(char *why, size_t why_cap);
void linux_audio_stop(LinuxAudio *a);
const HostAudio *linux_audio_host(LinuxAudio *a);

#endif
