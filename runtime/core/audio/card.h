#ifndef ELF_RUNTIME_CORE_AUDIO_CARD_H
#define ELF_RUNTIME_CORE_AUDIO_CARD_H

// The instance's sound card as Linux's ALSA shows it to programs (alsa-lib, and Wine through it): the
// directory /dev/snd with the card's control device and its one playback device, on the instance's
// sound (core/audio/audio.h). refactor/62-audio.md.

#include "core/fd/fd_table.h"
#include "core/guest.h"
#include "core/snapshot/snapshot.h"

#include <stdint.h>

struct Instance;

#define KERNEL_SOUND_DIRECTORY "snd"

typedef enum {
    KERNEL_SOUND_NONE = 0,
    KERNEL_SOUND_FOLDER,   // snd
    KERNEL_SOUND_CONTROL,  // snd/controlC0
    KERNEL_SOUND_PLAYBACK, // snd/pcmC0D0p
    KERNEL_SOUND_NODES,
} KernelSoundNode;

// What /dev/`name` is, of an instance with sound.
KernelSoundNode kernel_sound_node(const struct Instance *instance, const char *name);
void kernel_sound_stat(KernelSoundNode node, KernelStat *status);
// The name of a node inside the directory.
const char *kernel_sound_name(KernelSoundNode node);
int kernel_sound_open(struct Instance *instance, KernelSoundNode node, unsigned flags, GuestFdResource *out);

extern const KernelSnapshotFileKind kernel_sound_snapshot_kind;

#endif
