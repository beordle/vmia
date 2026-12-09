#ifndef ELF_RUNTIME_HOST_DARWIN_AUDIO_AQ_H
#define ELF_RUNTIME_HOST_DARWIN_AUDIO_AQ_H

#include "core/host_audio.h"

#include <stddef.h>

typedef struct DarwinAudio DarwinAudio;

// Starts a macOS/iOS AudioToolbox (AudioQueue) HostAudio backend via dlopen (zero link deps).
DarwinAudio *darwin_audio_start(char *why, size_t why_cap);
void darwin_audio_stop(DarwinAudio *a);
const HostAudio *darwin_audio_host(DarwinAudio *a);

#endif
