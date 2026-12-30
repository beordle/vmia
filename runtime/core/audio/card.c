#include "core/audio/card.h"

#include "core/audio/pcm.h"
#include "core/audio/snd_abi.h"
#include "core/event/waiter.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"

#include <stdlib.h>
#include <string.h>

static const struct {
    const char *name;
    uint32_t ino, mode, minor;
} nodes[KERNEL_SOUND_NODES] = {
    [KERNEL_SOUND_FOLDER] = {"", 523, 0040755u, 0},
    [KERNEL_SOUND_CONTROL] = {"controlC0", 524, 0020666u, SND_MINOR_CONTROL},
    [KERNEL_SOUND_PLAYBACK] = {"pcmC0D0p", 525, 0020666u, SND_MINOR_PLAYBACK},
};

KernelSoundNode kernel_sound_node(const struct Instance *instance, const char *name) {
    size_t length = strlen(KERNEL_SOUND_DIRECTORY);
    if (!instance || !instance->audio || strncmp(name, KERNEL_SOUND_DIRECTORY, length)) return KERNEL_SOUND_NONE;
    if (!name[length]) return KERNEL_SOUND_FOLDER;
    if (name[length] != '/') return KERNEL_SOUND_NONE;
    for (int node = KERNEL_SOUND_CONTROL; node < KERNEL_SOUND_NODES; ++node)
        if (!strcmp(name + length + 1, nodes[node].name)) return (KernelSoundNode)node;
    return KERNEL_SOUND_NONE;
}

const char *kernel_sound_name(KernelSoundNode node) { return nodes[node].name; }

void kernel_sound_stat(KernelSoundNode node, KernelStat *status) {
    *status = (KernelStat){.ino = nodes[node].ino, .mode = nodes[node].mode, .nlink = 1, .blksize = 4096};
    if (node == KERNEL_SOUND_FOLDER) {
        status->nlink = 2;
        return;
    }
    status->rdev_major = SND_MAJOR;
    status->rdev_minor = nodes[node].minor;
    status->rdev = ((uint64_t)SND_MAJOR << 8) | nodes[node].minor;
}

// ---- The control device: what the card is, and that it has one playback device and no mixer --------

typedef struct {
    int gone; // a fork's child: as core/audio/pcm.c's
    unsigned flags;
    KernelWaiterQueue events; // of its elements: it has none, so none comes
} ControlFile;

static int64_t next_device(const GuestMemory *memory, uint64_t address, int devices) {
    int32_t device;
    if (guest_copy_in(memory, address, &device, sizeof(device))) return -LINUX_EFAULT;
    device = device < 0 ? 0 : device == INT32_MAX ? device : device + 1;
    if (device >= devices) device = -1;
    return guest_copy_out(memory, address, &device, sizeof(device)) ? -LINUX_EFAULT : 0;
}

static int64_t put_int(const GuestMemory *memory, uint64_t address, int32_t value) {
    return guest_copy_out(memory, address, &value, sizeof(value)) ? -LINUX_EFAULT : 0;
}

static int64_t control_ioctl(void *object, const GuestMemory *memory, uint32_t request, uint64_t argument) {
    ControlFile *file = object;
    if (file->gone) return -LINUX_ENODEV;
    switch (request) {
    case SND_CTL_PVERSION: return put_int(memory, argument, SND_CTL_VERSION);
    case SND_CTL_CARD_INFO: {
        const SndCardInfo info = {.card = 0, .id = "vmia", .driver = "vmia", .name = "vmia", .longname = "vmia sound"};
        return guest_copy_out(memory, argument, &info, sizeof(info)) ? -LINUX_EFAULT : 0;
    }
    case SND_CTL_ELEM_LIST: {
        SndElemList list;
        if (guest_copy_in(memory, argument, &list, sizeof(list))) return -LINUX_EFAULT;
        list.used = list.count = 0;
        return guest_copy_out(memory, argument, &list, sizeof(list)) ? -LINUX_EFAULT : 0;
    }
    case SND_CTL_SUBSCRIBE_EVENTS: {
        int32_t subscribe;
        if (guest_copy_in(memory, argument, &subscribe, sizeof(subscribe))) return -LINUX_EFAULT;
        return subscribe < 0 ? put_int(memory, argument, 0) : 0; // below 0 asks whether it is
    }
    case SND_CTL_HWDEP_NEXT_DEVICE:
    case SND_CTL_RAWMIDI_NEXT_DEVICE: return next_device(memory, argument, 0);
    case SND_CTL_PCM_NEXT_DEVICE: return next_device(memory, argument, 1);
    case SND_CTL_PCM_INFO: {
        SndPcmInfo info;
        if (guest_copy_in(memory, argument, &info, sizeof(info))) return -LINUX_EFAULT;
        if (info.device) return -LINUX_ENXIO;
        if (info.stream < 0 || info.stream > 1) return -LINUX_EINVAL;
        if (info.stream) return -LINUX_ENOENT; // no capture
        if (info.subdevice) return -LINUX_ENXIO;
        kernel_pcm_info(&info);
        return guest_copy_out(memory, argument, &info, sizeof(info)) ? -LINUX_EFAULT : 0;
    }
    case SND_CTL_PCM_PREFER_SUBDEVICE: {
        int32_t subdevice;
        return guest_copy_in(memory, argument, &subdevice, sizeof(subdevice)) ? -LINUX_EFAULT : 0;
    }
    case SND_CTL_POWER_STATE: return put_int(memory, argument, 0); // D0
    default: break;
    }
    // Its elements' own requests (ELEM_INFO to ELEM_REMOVE, and the TLVs): it has none of that name.
    uint32_t number = request & 0xff;
    if (((request >> 8) & 0xff) == 'U' && ((number >= 0x11 && number <= 0x19 && number != 0x16) ||
                                          (number >= 0x1a && number <= 0x1c)))
        return -LINUX_ENOENT;
    return -LINUX_ENOTTY;
}

static int64_t control_read(void *object, void *buffer, size_t count, unsigned flags) {
    (void)object; (void)buffer; (void)count; (void)flags;
    return -LINUX_EAGAIN; // no event yet
}

static uint32_t control_poll(void *object) {
    (void)object;
    return 0;
}

static KernelWaiterQueue *control_wait_queue(void *object, int for_write) {
    (void)for_write;
    return &((ControlFile *)object)->events;
}

static int control_stat(void *object, KernelStat *out) {
    (void)object;
    kernel_sound_stat(KERNEL_SOUND_CONTROL, out);
    return 0;
}

static int control_get_flags(void *object) { return (int)((ControlFile *)object)->flags; }

static int control_set_flags(void *object, unsigned flags) {
    ControlFile *file = object;
    file->flags = (file->flags & KOPEN_ACCMODE) | (flags & (KOPEN_NONBLOCK | KOPEN_APPEND));
    return 0;
}

static int control_describe(void *object, char *out, size_t capacity) {
    (void)object;
    static const char path[] = "/dev/snd/controlC0";
    if (capacity < sizeof(path)) return -LINUX_ENAMETOOLONG;
    memcpy(out, path, sizeof(path));
    return 0;
}

static int control_after_fork(void *object, int in_child) {
    ControlFile *file = object;
    if (in_child) kernel_wq_forked(&file->events);
    return 0;
}

static int control_snapshot(void *object, SnapshotWriter *out) {
    ControlFile *file = object;
    snapshot_put_u32(out, KERNEL_SNAPSHOT_FILE_SOUND);
    snapshot_put_u32(out, KERNEL_SOUND_CONTROL);
    snapshot_put_u32(out, file->flags);
    return 0;
}

static void control_close(void *object) {
    ControlFile *file = object;
    kernel_wq_destroy(&file->events);
    free(file);
}

static const KernelFileOps control_ops = {
    .scope = KSCOPE_PROCESS,
    .after_fork = control_after_fork,
    .read = control_read,
    .ioctl_guest = control_ioctl,
    .concurrent_ioctl = 1, // its answers never change
    .poll_mask = control_poll,
    .wait_queue = control_wait_queue,
    .get_flags = control_get_flags,
    .set_flags = control_set_flags,
    .stat = control_stat,
    .describe = control_describe,
    .snapshot = control_snapshot,
    .close = control_close,
};

static int open_control(int gone, unsigned flags, GuestFdResource *out) {
    ControlFile *file = calloc(1, sizeof(*file));
    if (!file) return -LINUX_ENOMEM;
    file->gone = gone;
    file->flags = flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND);
    kernel_wq_init(&file->events);
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &control_ops};
    return 0;
}

int kernel_sound_open(struct Instance *instance, KernelSoundNode node, unsigned flags, GuestFdResource *out) {
    if (!instance || !instance->audio) return -LINUX_ENODEV;
    if (node == KERNEL_SOUND_CONTROL) return open_control(0, flags, out);
    if (node != KERNEL_SOUND_PLAYBACK) return -LINUX_ENODEV;
    if ((flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EINVAL; // Linux: a playback node's direction
    return kernel_pcm_open(instance, flags, out);
}

static int sound_restore(KernelSnapshotRestore *restore, uint32_t version, SnapshotReader *in, GuestFdResource *out) {
    (void)version;
    struct Instance *instance = restore && restore->process ? restore->process->instance : NULL;
    KernelAudio *audio = instance ? instance->audio : NULL; // without one the device is gone (-ENODEV)
    uint32_t node = snapshot_get_u32(in), flags = snapshot_get_u32(in);
    if (in->error) return in->error;
    if ((flags & ~(uint32_t)(KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND)) || (flags & KOPEN_ACCMODE) > KOPEN_RDWR)
        return -LINUX_EINVAL;
    if (node == KERNEL_SOUND_CONTROL) return open_control(!audio, flags, out);
    return node == KERNEL_SOUND_PLAYBACK ? kernel_pcm_restore(instance, flags, in, out) : -LINUX_EINVAL;
}

const KernelSnapshotFileKind kernel_sound_snapshot_kind = {KERNEL_SNAPSHOT_FILE_SOUND, 0, sound_restore, NULL};
