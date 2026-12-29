#ifndef ELF_RUNTIME_CORE_AUDIO_DSP_H
#define ELF_RUNTIME_CORE_AUDIO_DSP_H

// /dev/dsp (OSS character device 14:3), a player on the instance's sound (core/audio/audio.h).

#include "core/audio/audio.h"
#include "core/fd/fd_table.h"
#include "core/guest.h"

#include <stdint.h>

#define KERNEL_AUDIO_NODE "dsp"

struct Instance;

int kernel_audio_open(struct Instance *instance, unsigned flags, GuestFdResource *out);
void kernel_audio_stat(KernelStat *status);
int kernel_audio_file(const GuestFdResource *file);
int64_t kernel_audio_ioctl(const GuestFdResource *file, const GuestMemory *memory,
                           uint32_t request, uint64_t address);

#endif
