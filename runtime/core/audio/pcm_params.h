#ifndef ELF_RUNTIME_CORE_AUDIO_PCM_PARAMS_H
#define ELF_RUNTIME_CORE_AUDIO_PCM_PARAMS_H

// A PCM's configuration space (SNDRV_PCM_IOCTL_HW_REFINE and HW_PARAMS): the program names a set of
// values for each parameter, as masks and intervals, and gets back what of it the device can do. The
// parameters depend on each other (bytes on frames, times on the rate), so narrowing one narrows
// the rest, until nothing changes. No state, no locks: core/audio/pcm.c asks.

#include "core/audio/snd_abi.h"
#include "core/host_audio.h"

enum {
    PCM_RATE_MIN = 8000,
    PCM_RATE_MAX = 96000,
    PCM_CHANNELS_MAX = 2,
    PCM_SAMPLE_BITS = 16,
    PCM_BUFFER_BYTES_MAX = HOST_AUDIO_AHEAD,
    PCM_PERIOD_BYTES_MIN = 64,
    PCM_PERIOD_BYTES_MAX = 32768,
    PCM_PERIODS_MIN = 2,
    PCM_PERIODS_MAX = 1024,
};

typedef struct {
    uint32_t access; // SND_ACCESS_*
    uint32_t rate, channels, frame_bytes;
    uint32_t period_size, buffer_size; // frames
} PcmConfig;

// Narrows `params` to what the device can do: 0, or -EINVAL when nothing is left.
int pcm_params_refine(SndPcmHwParams *params);
// Refines, then settles every parameter on one value, as Linux picks it (the smallest rate,
// channels and period, the largest buffer): 0 with *config, or -EINVAL.
int pcm_params_choose(SndPcmHwParams *params, PcmConfig *config);

#endif
