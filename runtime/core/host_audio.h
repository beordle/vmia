#ifndef ELF_RUNTIME_CORE_HOST_AUDIO_H
#define ELF_RUNTIME_CORE_HOST_AUDIO_H

// Host audio playback primitives behind the instance's sound (core/audio/audio.h).
// No host headers or OS types here: every host supplies this callback table.

#include <stddef.h>
#include <stdint.h>

enum { HOST_AUDIO_AHEAD = 65536 };

typedef struct HostAudio {
    void *ctx;
    // Opens an audio playback stream (S16LE PCM). Returns stream id (> 0) or negative Linux errno.
    int64_t (*open)(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits);
    // Writes `bytes` of interleaved S16LE PCM to `stream`: those taken (> 0), or a negative Linux errno.
    // The guest's devices keep the time (core/audio/playhead.h) and get no further ahead of what is
    // heard than their buffer, HOST_AUDIO_AHEAD bytes at most: a host queues that much, in writes of
    // any size, so that this does not wait. Past it (a caller that keeps no time) it may.
    int64_t (*write)(void *ctx, uint32_t stream, const void *pcm, size_t bytes);
    // How far behind the samples it is given the host plays, for good: a stream's first sample is heard
    // this much after it was written, so that a guest that is late by less is not heard to be. The
    // guest's card then calls such a guest not late either, and reports the delay. 0 where the guest
    // runs on time (a native host); a browser's page does not promise that (refactor/62-audio.md).
    uint32_t lead_ms;
    // Optional: forgets what was written to `stream` and is not heard yet.
    void (*drop)(void *ctx, uint32_t stream);
    // Optional: waits until what was written to `stream` is heard, where the sound ends with the process.
    void (*drain)(void *ctx, uint32_t stream);
    // Closes `stream`.
    void (*close)(void *ctx, uint32_t stream);
    // Optional full-duplex capture (microphone / audio input, S16LE PCM).
    int64_t (*open_input)(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits);
    int64_t (*read)(void *ctx, uint32_t stream, void *pcm, size_t bytes);
    void (*close_input)(void *ctx, uint32_t stream);
} HostAudio;

#endif
