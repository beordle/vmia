// /dev/dsp (OSS character device 14:3) backed by HostAudio (core/host_audio.h).
#include "core/audio/dsp.h"

#include "core/host_sync.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    DSP_INO = 112,
    DSP_MAJOR = 14,
    DSP_MINOR = 3,
    AFMT_QUERY = 0x00000000,
    AFMT_S16_LE = 0x00000010,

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

struct KernelAudio {
    HostAudio host;
    KernelMutex lock;
};

typedef struct {
    KernelAudio *audio;
    uint32_t stream;
    uint32_t input_stream;
    uint32_t sample_rate;
    uint32_t channels;
    uint32_t bits;
    unsigned open_flags;
} DspFile;

KernelAudio *kernel_audio_new(const HostAudio *host) {
    if (!host || !host->open || !host->write || !host->close) return NULL;
    KernelAudio *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    a->host = *host;
    kernel_mutex_init(&a->lock);
    return a;
}

void kernel_audio_free(KernelAudio *audio) {
    if (!audio) return;
    kernel_mutex_destroy(&audio->lock);
    free(audio);
}

const HostAudio *kernel_audio_host(const KernelAudio *audio) {
    return audio ? &audio->host : NULL;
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
    kernel_mutex_lock(&a->lock);
    if (!f->stream) {
        int64_t id = a->host.open(a->host.ctx, f->sample_rate, f->channels, f->bits);
        if (id <= 0) {
            kernel_mutex_unlock(&a->lock);
            return id < 0 ? id : -LINUX_EIO;
        }
        f->stream = (uint32_t)id;
    }
    int64_t written = a->host.write(a->host.ctx, f->stream, buffer, count);
    kernel_mutex_unlock(&a->lock);
    return written;
}

static int64_t dsp_read(void *object, void *buffer, size_t count, unsigned flags) {
    (void)flags;
    DspFile *f = object;
    KernelAudio *a = f->audio;
    if (!a) return -LINUX_ENODEV;
    if (!count) return 0;
    if (!a->host.open_input || !a->host.read) return -LINUX_EPERM;
    kernel_mutex_lock(&a->lock);
    if (!f->input_stream) {
        int64_t id = a->host.open_input(a->host.ctx, f->sample_rate, f->channels, f->bits);
        if (id <= 0) {
            kernel_mutex_unlock(&a->lock);
            return id < 0 ? id : -LINUX_EIO;
        }
        f->input_stream = (uint32_t)id;
    }
    int64_t got = a->host.read(a->host.ctx, f->input_stream, buffer, count);
    kernel_mutex_unlock(&a->lock);
    return got;
}

static void dsp_close(void *object) {
    DspFile *f = object;
    KernelAudio *a = f->audio;
    if (a && (f->stream || f->input_stream)) {
        kernel_mutex_lock(&a->lock);
        if (f->stream) {
            if (a->host.drain) a->host.drain(a->host.ctx, f->stream);
            a->host.close(a->host.ctx, f->stream);
        }
        if (f->input_stream && a->host.close_input) {
            a->host.close_input(a->host.ctx, f->input_stream);
        }
        kernel_mutex_unlock(&a->lock);
    }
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
    if (in_child) f->audio = NULL;
    return 0;
}

static const KernelFileOps dsp_file_ops = {
    .scope = KSCOPE_PROCESS,
    .stat = dsp_stat,
    .get_flags = dsp_get_flags,
    .set_flags = dsp_set_flags,
    .read = dsp_read,
    .write = dsp_write,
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
    *out = (GuestFdResource){.metadata = f, .kind = GUEST_FILE_KERNEL, .ops = &dsp_file_ops};
    return 0;
}

int kernel_audio_file(const GuestFdResource *file) {
    return file && file->ops == &dsp_file_ops;
}

int64_t kernel_audio_ioctl(const GuestFdResource *file, const GuestMemory *memory,
                           uint32_t request, uint64_t address) {
    if (!kernel_audio_file(file) || !file->metadata) return -LINUX_ENOTTY;
    DspFile *f = file->metadata;
    KernelAudio *a = f->audio;
    if (!a) return -LINUX_ENODEV;
    switch (request) {
    case OSS_SNDCTL_DSP_RESET:
        return 0;
    case OSS_SNDCTL_DSP_SYNC:
        kernel_mutex_lock(&a->lock);
        if (f->stream && a->host.drain) a->host.drain(a->host.ctx, f->stream);
        kernel_mutex_unlock(&a->lock);
        return 0;
    case OSS_SNDCTL_DSP_SPEED: {
        int32_t rate = 0;
        if (guest_copy_in(memory, address, &rate, sizeof(rate))) return -LINUX_EFAULT;
        if (rate >= 8000 && rate <= 96000) f->sample_rate = (uint32_t)rate;
        rate = (int32_t)f->sample_rate;
        return guest_copy_out(memory, address, &rate, sizeof(rate)) ? -LINUX_EFAULT : 0;
    }
    case OSS_SNDCTL_DSP_STEREO: {
        int32_t stereo = 0;
        if (guest_copy_in(memory, address, &stereo, sizeof(stereo))) return -LINUX_EFAULT;
        f->channels = stereo ? 2 : 1;
        stereo = f->channels == 2 ? 1 : 0;
        return guest_copy_out(memory, address, &stereo, sizeof(stereo)) ? -LINUX_EFAULT : 0;
    }
    case OSS_SNDCTL_DSP_CHANNELS: {
        int32_t ch = 0;
        if (guest_copy_in(memory, address, &ch, sizeof(ch))) return -LINUX_EFAULT;
        if (ch == 1 || ch == 2) f->channels = (uint32_t)ch;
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
        int32_t info[4] = {4, 4, 4096, 16384};
        return guest_copy_out(memory, address, info, sizeof(info)) ? -LINUX_EFAULT : 0;
    }
    default:
        return -LINUX_ENOTTY;
    }
}
