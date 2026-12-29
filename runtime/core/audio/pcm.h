#ifndef ELF_RUNTIME_CORE_AUDIO_PCM_H
#define ELF_RUNTIME_CORE_AUDIO_PCM_H

// The card's playback device, /dev/snd/pcmC0D0p (core/audio/card.h). Each open of it is a substream of its
// own, which the host mixes with the others, so no program needs dmix and none finds it busy.

#include "core/audio/audio.h"
#include "core/audio/snd_abi.h"
#include "core/fd/fd_table.h"
#include "core/snapshot/snapshot.h"

struct Instance;

// Of an instance without sound the device is gone (-ENODEV to every call but close): what a restore opens there.
int kernel_pcm_open(struct Instance *instance, unsigned flags, GuestFdResource *out);
// What both the device and the card's control device say of it.
void kernel_pcm_info(SndPcmInfo *info);
int kernel_pcm_restore(struct Instance *instance, unsigned flags, SnapshotReader *in, GuestFdResource *out);

#endif
