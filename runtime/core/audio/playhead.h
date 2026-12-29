#ifndef ELF_RUNTIME_CORE_AUDIO_PLAYHEAD_H
#define ELF_RUNTIME_CORE_AUDIO_PLAYHEAD_H

// Where a stream's playback is: the guest's clock counts the frames, the same on every host, whatever
// the host does with the samples (refactor/62-audio.md, section 2). Frames are counted from the start.

#include <stdint.h>

typedef struct {
    uint32_t rate;      // frames a second
    int64_t started_ns; // monotonic
} Playhead;

// The frames played by `now`.
static inline uint64_t playhead_at(const Playhead *head, int64_t now) {
    if (now <= head->started_ns) return 0;
    uint64_t passed = (uint64_t)(now - head->started_ns);
    return passed / 1000000000u * head->rate + passed % 1000000000u * head->rate / 1000000000u;
}

// When frame `frame` is played (the first time playhead_at says so).
static inline int64_t playhead_when(const Playhead *head, uint64_t frame) {
    if (frame / head->rate > (uint64_t)(INT64_MAX - head->started_ns) / 1000000000u - 1) return INT64_MAX;
    return head->started_ns + (int64_t)(frame / head->rate * 1000000000u +
                                        (frame % head->rate * 1000000000u + head->rate - 1) / head->rate);
}

#endif
