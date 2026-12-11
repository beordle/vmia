#ifndef ELF_RUNTIME_CORE_HOST_AUDIO_H
#define ELF_RUNTIME_CORE_HOST_AUDIO_H

// Host audio playback primitives that core/audio/dsp.c drives behind /dev/dsp.
// No host headers or OS types here: every host supplies this callback table.

#include <stddef.h>
#include <stdint.h>

typedef struct HostAudio {
    void *ctx;
    // Opens an audio playback stream (S16LE PCM). Returns stream id (> 0) or negative Linux errno.
    int64_t (*open)(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits);
    // Writes `bytes` of interleaved S16LE PCM to `stream`. Returns bytes accepted or negative Linux errno.
    int64_t (*write)(void *ctx, uint32_t stream, const void *pcm, size_t bytes);
    // Optional: drains queued audio on `stream`.
    void (*drain)(void *ctx, uint32_t stream);
    // Closes `stream`.
    void (*close)(void *ctx, uint32_t stream);
    // Optional full-duplex capture (microphone / audio input, S16LE PCM).
    int64_t (*open_input)(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits);
    int64_t (*read)(void *ctx, uint32_t stream, void *pcm, size_t bytes);
    void (*close_input)(void *ctx, uint32_t stream);
} HostAudio;

#endif
