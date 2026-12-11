#ifndef ELF_RUNTIME_HOST_WASM_AUDIO_H
#define ELF_RUNTIME_HOST_WASM_AUDIO_H

#include "core/host_audio.h"

// Returns the HostAudio callback table backed by JS WebAudio imports in module "env".
const HostAudio *wasm_audio_host(void);

#endif
