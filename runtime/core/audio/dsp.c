// /dev/dsp (OSS character device 14:3) backed by HostAudio (core/host_audio.h).
#include "core/audio/dsp.h"

#include "core/audio/playhead.h"
#include "core/event/waiter.h"
#include "core/fd/fd_events.h"
#include "core/host_sync.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/task/clock.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    DSP_INO = 112,
    DSP_MAJOR = 14,
    DSP_MINOR = 3,
    AFMT_QUERY = 0x00000000,
    AFMT_S16_LE = 0x00000010,
    DSP_FRAGMENTS = 4,
    DSP_FRAGMENT_BYTES = 4096,
    DSP_BUFFER_BYTES = DSP_FRAGMENTS * DSP_FRAGMENT_BYTES,

    // Standard Linux OSS ioctl numbers (<linux/soundcard.h>).
    OSS_SNDCTL_DSP_RESET = 0x00005000u,
    OSS_SNDCTL_DSP_SYNC = 0x00005001u,
    OSS_SNDCTL_DSP_SPEED = 0xC0045002u,
    OSS_SNDCTL_DSP_STEREO = 0xC0045003u,
    OSS_SNDCTL_DSP_SETFMT = 0xC0045005u,
    OSS_SNDCTL_DSP_CHANNELS = 0xC0045006u,
    OSS_SNDCTL_DSP_GETFMTS = 0x8004500Bu,
    OSS_SNDCTL_DSP_GETOSPACE = 0x8010500Cu,
};

typedef struct {
    KernelAudio *audio;
    uint32_t stream;
    uint32_t input_stream;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits;
    unsigned open_flags;
    // A writer is held to a buffer ahead of the clock, as by a device, whatever the host takes.
    KernelMutex lock;
    KernelWaiterQueue changed;
    Playhead head;
    uint64_t written; // bytes since the clock started; 0 while it stands
} DspFile;

static uint32_t frame_bytes(const DspFile *f) { return f->channels * (f->bits / 8); }

// The bytes it has room for. A device that ran dry starts its clock again with the next write.
static uint64_t room(DspFile *f) {
    if (f->written && playhead_at(&f->head, kernel_clock_monotonic_ns()) * frame_bytes(f) >= f->written) f->written = 0;
    if (!f->written) return DSP_BUFFER_BYTES;
    uint64_t ahead = f->written - playhead_at(&f->head, kernel_clock_monotonic_ns()) * frame_bytes(f);
    return ahead < DSP_BUFFER_BYTES ? DSP_BUFFER_BYTES - ahead : 0;
}

static int64_t dsp_next_deadline(void *object, uint32_t interest) {
    DspFile *f = object;
    if (!f->audio || !(interest & GUEST_EVENT_OUT)) return -1;
    kernel_mutex_lock(&f->lock);
    int64_t when = -1;
    if (f->written) {
        // The next fragment's room.
        uint64_t wanted = f->written + DSP_FRAGMENT_BYTES;
        when = playhead_when(&f->head, wanted > DSP_BUFFER_BYTES
                                           ? (wanted - DSP_BUFFER_BYTES + frame_bytes(f) - 1) / frame_bytes(f) : 0);
    }
    kernel_mutex_unlock(&f->lock);
    return when;
}

static uint32_t dsp_poll(void *object) {
    DspFile *f = object;
    uint32_t ready = GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
    if (!f->audio) return ready | GUEST_EVENT_ERR;
    if (kernel_audio_host(f->audio)->read) ready |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
    kernel_mutex_lock(&f->lock);
    if (room(f) < DSP_FRAGMENT_BYTES) ready &= ~(uint32_t)(GUEST_EVENT_OUT | GUEST_EVENT_WRNORM);
    kernel_mutex_unlock(&f->lock);
    return ready;
}

static KernelWaiterQueue *dsp_wait_queue(void *object, int for_write) {
    (void)for_write;
    return &((DspFile *)object)->changed;
}

void kernel_audio_stat(KernelStat *status) {
    *status = (KernelStat){
        .ino = DSP_INO,
        .mode = 0020666u,
        .nlink = 1,
        .rdev_major = DSP_MAJOR,
        .rdev_minor = DSP_MINOR,
        .rdev = ((uint64_t)DSP_MAJOR << 8) | DSP_MINOR,
        .blksize = 4096,
    };
}

static int dsp_stat(void *object, KernelStat *status) {
    (void)object;
    kernel_audio_stat(status);
    return 0;
}

static int dsp_get_flags(void *object) {
    return (int)((DspFile *)object)->open_flags;
}

static int dsp_set_flags(void *object, unsigned flags) {
    DspFile *f = object;
    f->open_flags = (f->open_flags & KOPEN_ACCMODE) | (flags & ~KOPEN_ACCMODE);
    return 0;
}

static int64_t dsp_write(void *object, const void *buffer, size_t count, unsigned flags) {
    (void)flags;
    DspFile *f = object;
    KernelAudio *a = f->audio;
    if (!a) return -LINUX_ENODEV;
    if (!count) return 0;
    kernel_mutex_lock(&f->lock);
    uint64_t free = room(f);
    int64_t result = 0;
    if (count > free) count = (size_t)free;
    if (count < frame_bytes(f) && free < frame_bytes(f)) result = -LINUX_EAGAIN;
    if (!result && !f->stream) {
        int64_t id = kernel_audio_play(a, f->sample_rate, f->channels);
        if (id < 0) result = id;
        else f->stream = (uint32_t)id;
    }
    if (!result) result = kernel_audio_write(a, f->stream, buffer, count);
    if (!result) {
        if (!f->written) f->head = (Playhead){.rate = f->sample_rate, .started_ns = kernel_clock_monotonic_ns()};
        f->written += count;
        result = (int64_t)count;
    }
    kernel_mutex_unlock(&f->lock);
    return result;
}

static int64_t dsp_read(void *object, void *buffer, size_t count, unsigned flags) {
    (void)flags;
    DspFile *f = object;
    KernelAudio *a = f->audio;
    if (!a) return -LINUX_ENODEV;
    if (!count) return 0;
    if (!f->input_stream) {
        int64_t id = kernel_audio_record(a, f->sample_rate, f->channels);
        if (id < 0) return id;
        f->input_stream = (uint32_t)id;
    }
    return kernel_audio_read(a, f->input_stream, buffer, count);
}

static void dsp_close(void *object) {
    DspFile *f = object;
    KernelAudio *a = f->audio;
    if (a && f->stream) {
        kernel_audio_drain(a, f->stream);
        kernel_audio_stop(a, f->stream);
    }
    if (a && f->input_stream) kernel_audio_stop_recording(a, f->input_stream);
    kernel_wq_destroy(&f->changed);
    kernel_mutex_destroy(&f->lock);
    free(f);
}

static int dsp_describe(void *object, char *out, size_t capacity) {
    (void)object;
    return snprintf(out, capacity, "/dev/%s", KERNEL_AUDIO_NODE) < (int)capacity ? 0 : -LINUX_ENAMETOOLONG;
}

static int dsp_after_fork(void *object, int in_child) {
    DspFile *f = object;
    // The inherited backend may hold the parent's audio connection and locks.
    // Retain the descriptor in the child, with its host stream detached.
    if (!in_child) return 0;
    f->audio = NULL;
    kernel_mutex_init(&f->lock);
    kernel_wq_forked(&f->changed);
    return 0;
}

static const KernelFileOps dsp_file_ops = {
    .scope = KSCOPE_PROCESS,
    .stat = dsp_stat,
    .get_flags = dsp_get_flags,
    .set_flags = dsp_set_flags,
    .read = dsp_read,
    .write = dsp_write,
    .poll_mask = dsp_poll,
    .wait_queue = dsp_wait_queue,
    .next_deadline_ns = dsp_next_deadline,
    .describe = dsp_describe,
    .after_fork = dsp_after_fork,
    .close = dsp_close,
};

int kernel_audio_open(struct Instance *instance, unsigned flags, GuestFdResource *out) {
    if (!instance || !instance->audio) return -LINUX_ENODEV;
    DspFile *f = calloc(1, sizeof(*f));
    if (!f) return -LINUX_ENOMEM;
    f->audio = instance->audio;
    f->sample_rate = 48000;
    f->channels = 2;
    f->bits = 16;
    f->open_flags = flags;
    kernel_mutex_init(&f->lock);
    kernel_wq_init(&f->changed);
    *out = (GuestFdResource){.metadata = f, .kind = GUEST_FILE_KERNEL, .ops = &dsp_file_ops};
    return 0;
}

int kernel_audio_file(const GuestFdResource *file) {
    return file && file->ops == &dsp_file_ops;
}

// The next write opens a stream of the new kind; what was written is still heard.
static void set_format(DspFile *f, uint32_t rate, uint32_t channels) {
    kernel_mutex_lock(&f->lock);
    if ((rate != f->sample_rate || channels != f->channels) && f->stream) {
        kernel_audio_stop(f->audio, f->stream);
        f->stream = 0;
        f->written = 0;
    }
    f->sample_rate = rate;
    f->channels = channels;
    kernel_mutex_unlock(&f->lock);
}

int64_t kernel_audio_ioctl(const GuestFdResource *file, const GuestMemory *memory,
                           uint32_t request, uint64_t address) {
    if (!kernel_audio_file(file) || !file->metadata) return -LINUX_ENOTTY;
    DspFile *f = file->metadata;
    KernelAudio *a = f->audio;
    if (!a) return -LINUX_ENODEV;
    switch (request) {
    case OSS_SNDCTL_DSP_RESET:
        kernel_mutex_lock(&f->lock);
        if (f->stream) kernel_audio_drop(a, f->stream);
        f->written = 0;
        kernel_mutex_unlock(&f->lock);
        kernel_wq_notify(&f->changed, GUEST_EVENT_OUT);
        return 0;
    case OSS_SNDCTL_DSP_SYNC:
        if (f->stream) kernel_audio_drain(a, f->stream);
        return 0;
    case OSS_SNDCTL_DSP_SPEED: {
        int32_t rate = 0;
        if (guest_copy_in(memory, address, &rate, sizeof(rate))) return -LINUX_EFAULT;
        if (rate >= 8000 && rate <= 96000) set_format(f, (uint32_t)rate, f->channels);
        rate = (int32_t)f->sample_rate;
        return guest_copy_out(memory, address, &rate, sizeof(rate)) ? -LINUX_EFAULT : 0;
    }
    case OSS_SNDCTL_DSP_STEREO: {
        int32_t stereo = 0;
        if (guest_copy_in(memory, address, &stereo, sizeof(stereo))) return -LINUX_EFAULT;
        set_format(f, f->sample_rate, stereo ? 2 : 1);
        stereo = f->channels == 2 ? 1 : 0;
        return guest_copy_out(memory, address, &stereo, sizeof(stereo)) ? -LINUX_EFAULT : 0;
    }
    case OSS_SNDCTL_DSP_CHANNELS: {
        int32_t ch = 0;
        if (guest_copy_in(memory, address, &ch, sizeof(ch))) return -LINUX_EFAULT;
        if (ch == 1 || ch == 2) set_format(f, f->sample_rate, (uint32_t)ch);
        ch = (int32_t)f->channels;
        return guest_copy_out(memory, address, &ch, sizeof(ch)) ? -LINUX_EFAULT : 0;
    }
    case OSS_SNDCTL_DSP_SETFMT: {
        int32_t fmt = 0;
        if (guest_copy_in(memory, address, &fmt, sizeof(fmt))) return -LINUX_EFAULT;
        if (fmt != AFMT_QUERY) f->bits = 16;
        fmt = AFMT_S16_LE;
        return guest_copy_out(memory, address, &fmt, sizeof(fmt)) ? -LINUX_EFAULT : 0;
    }
    case OSS_SNDCTL_DSP_GETFMTS: {
        int32_t fmts = AFMT_S16_LE;
        return guest_copy_out(memory, address, &fmts, sizeof(fmts)) ? -LINUX_EFAULT : 0;
    }
    case OSS_SNDCTL_DSP_GETOSPACE: {
        kernel_mutex_lock(&f->lock);
        int32_t free = (int32_t)room(f);
        kernel_mutex_unlock(&f->lock);
        int32_t info[4] = {free / DSP_FRAGMENT_BYTES, DSP_FRAGMENTS, DSP_FRAGMENT_BYTES, free};
        return guest_copy_out(memory, address, info, sizeof(info)) ? -LINUX_EFAULT : 0;
    }
    default:
        return -LINUX_ENOTTY;
    }
}
