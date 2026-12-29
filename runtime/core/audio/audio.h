#ifndef ELF_RUNTIME_CORE_AUDIO_AUDIO_H
#define ELF_RUNTIME_CORE_AUDIO_AUDIO_H

// An instance's sound (`--audio`): the host's playback and capture (core/host_audio.h), which the guest's
// sound devices share: /dev/dsp (core/audio/dsp.h) and the ALSA card of /dev/snd (core/audio/card.h).
// Each open device plays a stream of its own, and the host mixes them.

#include "core/host_audio.h"

#include <stddef.h>
#include <stdint.h>

typedef struct KernelAudio KernelAudio;

KernelAudio *kernel_audio_new(const HostAudio *host);
void kernel_audio_free(KernelAudio *audio);
const HostAudio *kernel_audio_host(const KernelAudio *audio);

// The host's playback, one call at a time. S16LE, interleaved.
// The stream (> 0), or a negative errno.
int64_t kernel_audio_play(KernelAudio *audio, uint32_t rate, uint32_t channels);
// All of `pcm`: 0, or a negative errno.
int kernel_audio_write(KernelAudio *audio, uint32_t stream, const void *pcm, size_t bytes);
// Forgets what was written and is not heard yet, where the host can.
void kernel_audio_drop(KernelAudio *audio, uint32_t stream);
void kernel_audio_drain(KernelAudio *audio, uint32_t stream);
// What was written is still heard.
void kernel_audio_stop(KernelAudio *audio, uint32_t stream);
// Capture: as the host's own operations (core/host_audio.h); -EPERM where it has none.
int64_t kernel_audio_record(KernelAudio *audio, uint32_t rate, uint32_t channels);
int64_t kernel_audio_read(KernelAudio *audio, uint32_t stream, void *pcm, size_t bytes);
void kernel_audio_stop_recording(KernelAudio *audio, uint32_t stream);

#endif
