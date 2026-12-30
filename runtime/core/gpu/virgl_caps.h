#ifndef ELF_RUNTIME_CORE_GPU_VIRGL_CAPS_H
#define ELF_RUNTIME_CORE_GPU_VIRGL_CAPS_H

// What a guest's virgl driver is told the GPU can do (struct virgl_caps_v2 of virgl_hw.h, of which virgl_caps_v1 is
// the beginning; tests/gpu/wire_matches.c asserts that the layout agrees). A program that was told of a
// format or a limit goes on using it after a snapshot is restored, so the GPU there must have it: what is
// told can be held to a baseline that many GPUs have (refactor/63-gpu-snapshot.md, section 8), and a
// restore asks whether the one here has what was told.

#include <stddef.h>
#include <stdint.h>

enum { VIRGL_CAPS_WORDS = 352, VIRGL_CAPS_V1_WORDS = 77 };

// Takes out of `caps` what `limits` does not have too, `words` of each.
void virgl_caps_limit(uint32_t *caps, const uint32_t *limits, size_t words);

// What `told` has and `host` has not, as a few words for a message, or NULL.
const char *virgl_caps_missing(const uint32_t *host, const uint32_t *told, size_t words);

// The baseline `name` ("virgl-es30", "virgl-es30-bc"), VIRGL_CAPS_WORDS of it, or NULL.
const uint32_t *virgl_caps_baseline(const char *name);

#endif
