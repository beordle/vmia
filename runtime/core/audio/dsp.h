#ifndef ELF_RUNTIME_CORE_AUDIO_DSP_H
#define ELF_RUNTIME_CORE_AUDIO_DSP_H

// /dev/dsp (OSS character device 14:3) backed by HostAudio (core/host_audio.h).

#include "core/fd/fd_table.h"
#include "core/guest.h"
#include "core/host_audio.h"

#include <stdint.h>

#define KERNEL_AUDIO_NODE "dsp"

struct Instance;
typedef struct KernelAudio KernelAudio;

KernelAudio *kernel_audio_new(const HostAudio *host);
void kernel_audio_free(KernelAudio *audio);
const HostAudio *kernel_audio_host(const KernelAudio *audio);

int kernel_audio_open(struct Instance *instance, unsigned flags, GuestFdResource *out);
void kernel_audio_stat(KernelStat *status);
int kernel_audio_file(const GuestFdResource *file);
int64_t kernel_audio_ioctl(const GuestFdResource *file, const GuestMemory *memory,
                           uint32_t request, uint64_t address);

#endif
