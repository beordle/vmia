// Linux host audio backend: tries ALSA (libasound.so.2), then PulseAudio (libpulse-simple.so.0),
// then direct kernel ALSA PCM ioctls (/dev/snd/pcmC0D0p) for static musl / minimal Linux hosts.
#include "host/linux/audio_alsa.h"
#include "core/linux_errno.h"

#include <dlfcn.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <sound/asound.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <unistd.h>

enum {
    LINUX_AUDIO_MAX_STREAMS = 8,
    VMIA_ALSA_STREAM_PLAYBACK = 0,
    VMIA_ALSA_FORMAT_S16_LE = 2,
    VMIA_ALSA_ACCESS_RW_INTERLEAVED = 3,
    PA_STREAM_PLAYBACK = 1,
    PA_SAMPLE_S16LE = 3,
    ALSA_BUFFER_US = 400000, // HOST_AUDIO_AHEAD at 44100 Hz stereo; start_playing makes it heard at once
};

typedef struct {
    int format;
    uint32_t rate;
    uint8_t channels;
} PaSampleSpec;

typedef int (*SndPcmOpenFn)(void **, const char *, int, int);
typedef int (*SndPcmSetParamsFn)(void *, int, int, unsigned int, unsigned int, int, unsigned int);
typedef long (*SndPcmWriteiFn)(void *, const void *, unsigned long);
typedef int (*SndPcmPrepareFn)(void *);
typedef int (*SndPcmDrainFn)(void *);
typedef int (*SndPcmCloseFn)(void *);

typedef void *(*PaSimpleNewFn)(const char *, const char *, int, const char *, const char *,
                               const PaSampleSpec *, const void *, const void *, int *);
typedef int (*PaSimpleWriteFn)(void *, const void *, size_t, int *);
typedef int (*PaSimpleDrainFn)(void *, int *);
typedef void (*PaSimpleFreeFn)(void *);

typedef struct {
    int in_use;
    void *handle;
    int fd;
    uint32_t frame_bytes;
} LinuxAudioStream;

struct LinuxAudio {
    void *lib;
    int mode; // 0 = libasound, 1 = libpulse, 2 = direct /dev/snd/pcmC0D0p
    SndPcmOpenFn alsa_open;
    SndPcmSetParamsFn alsa_set_params;
    SndPcmWriteiFn alsa_writei;
    SndPcmPrepareFn alsa_prepare;
    SndPcmDrainFn alsa_drain;
    SndPcmDrainFn alsa_drop;
    SndPcmDrainFn alsa_start;
    SndPcmCloseFn alsa_close;
    PaSimpleNewFn pa_new;
    PaSimpleWriteFn pa_write;
    PaSimpleDrainFn pa_drain;
    PaSimpleDrainFn pa_flush;
    PaSimpleFreeFn pa_free;
    LinuxAudioStream streams[LINUX_AUDIO_MAX_STREAMS];
    HostAudio host;
};

static void hw_set_mask(struct snd_pcm_hw_params *p, int var, unsigned int bit) {
    struct snd_mask *m = &p->masks[var - SNDRV_PCM_HW_PARAM_FIRST_MASK];
    memset(m->bits, 0, sizeof(m->bits));
    m->bits[bit / 32] = 1u << (bit % 32);
}

static void hw_set_interval(struct snd_pcm_hw_params *p, int var, unsigned int min_v, unsigned int max_v) {
    struct snd_interval *iv = &p->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL];
    iv->min = min_v;
    iv->max = max_v;
    iv->openmin = 0;
    iv->openmax = 0;
    iv->integer = 1;
    iv->empty = 0;
}

static unsigned int hw_get_interval_min(const struct snd_pcm_hw_params *p, int var) {
    return p->intervals[var - SNDRV_PCM_HW_PARAM_FIRST_INTERVAL].min;
}

static int kernel_pcm_open(uint32_t sample_rate, uint32_t channels) {
    int fd = open("/dev/snd/pcmC0D0p", O_RDWR | O_CLOEXEC);
    if (fd < 0) return -1;

    struct snd_pcm_hw_params hw;
    memset(&hw, 0, sizeof(hw));
    for (int i = SNDRV_PCM_HW_PARAM_FIRST_MASK; i <= SNDRV_PCM_HW_PARAM_LAST_MASK; ++i)
        memset(hw.masks[i - SNDRV_PCM_HW_PARAM_FIRST_MASK].bits, 0xff, sizeof(hw.masks[0].bits));
    for (int i = SNDRV_PCM_HW_PARAM_FIRST_INTERVAL; i <= SNDRV_PCM_HW_PARAM_LAST_INTERVAL; ++i)
        hw_set_interval(&hw, i, 0, UINT_MAX);
    hw.rmask = ~0u;
    hw.cmask = 0;
    hw.info = ~0u;

    hw_set_mask(&hw, SNDRV_PCM_HW_PARAM_ACCESS, SNDRV_PCM_ACCESS_RW_INTERLEAVED);
    hw_set_mask(&hw, SNDRV_PCM_HW_PARAM_FORMAT, SNDRV_PCM_FORMAT_S16_LE);
    hw_set_mask(&hw, SNDRV_PCM_HW_PARAM_SUBFORMAT, SNDRV_PCM_SUBFORMAT_STD);
    hw_set_interval(&hw, SNDRV_PCM_HW_PARAM_CHANNELS, channels, channels);
    hw_set_interval(&hw, SNDRV_PCM_HW_PARAM_RATE, sample_rate, sample_rate);
    hw_set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE, 256, 4096);
    hw_set_interval(&hw, SNDRV_PCM_HW_PARAM_PERIODS, 2, 8);

    if (ioctl(fd, SNDRV_PCM_IOCTL_HW_PARAMS, &hw) < 0) {
        close(fd);
        return -1;
    }

    unsigned int period_size = hw_get_interval_min(&hw, SNDRV_PCM_HW_PARAM_PERIOD_SIZE);
    unsigned int buffer_size = hw_get_interval_min(&hw, SNDRV_PCM_HW_PARAM_BUFFER_SIZE);
    if (!period_size) period_size = 1024;
    if (buffer_size < period_size * 2) buffer_size = period_size * 4;

    struct snd_pcm_sw_params sw;
    memset(&sw, 0, sizeof(sw));
    sw.tstamp_mode = SNDRV_PCM_TSTAMP_NONE;
    sw.period_step = 1;
    sw.avail_min = period_size;
    sw.start_threshold = 1;
    sw.stop_threshold = buffer_size;
    sw.boundary = buffer_size;
    while (sw.boundary * 2 <= (unsigned long)(LONG_MAX / 2)) sw.boundary *= 2;
    if (ioctl(fd, SNDRV_PCM_IOCTL_SW_PARAMS, &sw) < 0 || ioctl(fd, SNDRV_PCM_IOCTL_PREPARE) < 0) {
        close(fd);
        return -1;
    }
    return fd;
}

static int64_t la_open(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits) {
    LinuxAudio *a = ctx;
    if (bits != 16 || (channels != 1 && channels != 2)) return -LINUX_EINVAL;
    int slot = -1;
    for (int i = 0; i < LINUX_AUDIO_MAX_STREAMS; ++i)
        if (!a->streams[i].in_use) { slot = i; break; }
    if (slot < 0) return -LINUX_EMFILE;
    LinuxAudioStream *s = &a->streams[slot];
    s->fd = -1;
    s->handle = NULL;
    s->frame_bytes = channels * 2;
    if (a->mode == 2) {
        s->fd = kernel_pcm_open(sample_rate, channels);
        if (s->fd < 0) return -LINUX_EIO;
    } else if (a->mode == 1) {
        PaSampleSpec spec = {.format = PA_SAMPLE_S16LE, .rate = sample_rate, .channels = (uint8_t)channels};
        int err = 0;
        s->handle = a->pa_new(NULL, "vmia", PA_STREAM_PLAYBACK, NULL, "guest", &spec, NULL, NULL, &err);
        if (!s->handle) return -LINUX_EIO;
    } else {
        if (a->alsa_open(&s->handle, "default", VMIA_ALSA_STREAM_PLAYBACK, 0) < 0 || !s->handle)
            return -LINUX_EIO;
        if (a->alsa_set_params(s->handle, VMIA_ALSA_FORMAT_S16_LE, VMIA_ALSA_ACCESS_RW_INTERLEAVED,
                               channels, sample_rate, 1, ALSA_BUFFER_US) < 0) {
            a->alsa_close(s->handle);
            s->handle = NULL;
            return -LINUX_EIO;
        }
    }
    s->in_use = 1;
    return (int64_t)(slot + 1);
}

static int64_t la_write(void *ctx, uint32_t stream, const void *pcm, size_t bytes) {
    LinuxAudio *a = ctx;
    if (stream == 0 || stream > LINUX_AUDIO_MAX_STREAMS) return -LINUX_EBADF;
    LinuxAudioStream *s = &a->streams[stream - 1];
    if (!s->in_use) return -LINUX_EBADF;
    if (a->mode == 2) {
        if (s->fd < 0) return -LINUX_EBADF;
        unsigned long frames = (unsigned long)(bytes / s->frame_bytes);
        if (!frames) return (int64_t)bytes;
        struct snd_xferi xfer = {.result = 0, .buf = (void *)pcm, .frames = frames};
        if (ioctl(s->fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer) < 0) {
            if (errno == EPIPE && ioctl(s->fd, SNDRV_PCM_IOCTL_PREPARE) == 0 &&
                ioctl(s->fd, SNDRV_PCM_IOCTL_WRITEI_FRAMES, &xfer) == 0) {
                return (int64_t)((size_t)xfer.result * s->frame_bytes);
            }
            return -LINUX_EIO;
        }
        return (int64_t)((size_t)xfer.result * s->frame_bytes);
    }
    if (!s->handle) return -LINUX_EBADF;
    if (a->mode == 1) {
        int err = 0;
        return a->pa_write(s->handle, pcm, bytes, &err) < 0 ? -LINUX_EIO : (int64_t)bytes;
    }
    unsigned long frames = (unsigned long)(bytes / s->frame_bytes);
    if (!frames) return (int64_t)bytes;
    long wr = a->alsa_writei(s->handle, pcm, frames);
    if (wr < 0 && a->alsa_prepare) {
        a->alsa_prepare(s->handle);
        wr = a->alsa_writei(s->handle, pcm, frames);
    }
    // alsa-lib would start with the buffer full; refused where it already plays.
    if (wr > 0 && a->alsa_start) (void)a->alsa_start(s->handle);
    return wr < 0 ? -LINUX_EIO : (int64_t)((size_t)wr * s->frame_bytes);
}

static void la_drop(void *ctx, uint32_t stream) {
    LinuxAudio *a = ctx;
    if (stream == 0 || stream > LINUX_AUDIO_MAX_STREAMS) return;
    LinuxAudioStream *s = &a->streams[stream - 1];
    if (!s->in_use) return;
    int err = 0;
    if (a->mode == 2 && s->fd >= 0) {
        if (ioctl(s->fd, SNDRV_PCM_IOCTL_DROP) == 0) (void)ioctl(s->fd, SNDRV_PCM_IOCTL_PREPARE);
    } else if (a->mode == 1 && s->handle && a->pa_flush) {
        a->pa_flush(s->handle, &err);
    } else if (a->mode == 0 && s->handle && a->alsa_drop && a->alsa_prepare) {
        a->alsa_drop(s->handle);
        a->alsa_prepare(s->handle);
    }
}

static void la_drain(void *ctx, uint32_t stream) {
    LinuxAudio *a = ctx;
    if (stream == 0 || stream > LINUX_AUDIO_MAX_STREAMS) return;
    LinuxAudioStream *s = &a->streams[stream - 1];
    if (!s->in_use) return;
    if (a->mode == 2) {
        if (s->fd >= 0) (void)ioctl(s->fd, SNDRV_PCM_IOCTL_DRAIN);
        return;
    }
    if (!s->handle) return;
    if (a->mode == 1 && a->pa_drain) { int err = 0; a->pa_drain(s->handle, &err); }
    else if (a->mode == 0 && a->alsa_drain) a->alsa_drain(s->handle);
}

static void la_close(void *ctx, uint32_t stream) {
    LinuxAudio *a = ctx;
    if (stream == 0 || stream > LINUX_AUDIO_MAX_STREAMS) return;
    LinuxAudioStream *s = &a->streams[stream - 1];
    if (!s->in_use) return;
    if (a->mode == 2) {
        if (s->fd >= 0) close(s->fd);
    } else if (s->handle) {
        if (a->mode == 1) a->pa_free(s->handle);
        else a->alsa_close(s->handle);
    }
    memset(s, 0, sizeof(*s));
    s->fd = -1;
}

LinuxAudio *linux_audio_start(char *why, size_t why_cap) {
    LinuxAudio *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    for (int i = 0; i < LINUX_AUDIO_MAX_STREAMS; ++i) a->streams[i].fd = -1;
    void *lib = dlopen("libasound.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (lib) {
        a->lib = lib;
#define SYM(f, n) do { void *_p = dlsym(lib, n); memcpy(&a->f, &_p, sizeof(_p)); } while (0)
        SYM(alsa_open, "snd_pcm_open"); SYM(alsa_set_params, "snd_pcm_set_params");
        SYM(alsa_writei, "snd_pcm_writei"); SYM(alsa_prepare, "snd_pcm_prepare");
        SYM(alsa_drain, "snd_pcm_drain"); SYM(alsa_drop, "snd_pcm_drop"); SYM(alsa_start, "snd_pcm_start"); SYM(alsa_close, "snd_pcm_close");
#undef SYM
        if (a->alsa_open && a->alsa_set_params && a->alsa_writei && a->alsa_close) {
            a->mode = 0;
            a->host = (HostAudio){.ctx = a, .open = la_open, .write = la_write, .drop = la_drop, .drain = la_drain, .close = la_close};
            return a;
        }
        dlclose(lib);
        a->lib = NULL;
    }
    lib = dlopen("libpulse-simple.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (lib) {
        a->lib = lib;
        a->mode = 1;
#define SYM(f, n) do { void *_p = dlsym(lib, n); memcpy(&a->f, &_p, sizeof(_p)); } while (0)
        SYM(pa_new, "pa_simple_new"); SYM(pa_write, "pa_simple_write");
        SYM(pa_drain, "pa_simple_drain"); SYM(pa_flush, "pa_simple_flush"); SYM(pa_free, "pa_simple_free");
#undef SYM
        if (a->pa_new && a->pa_write && a->pa_free) {
            a->host = (HostAudio){.ctx = a, .open = la_open, .write = la_write, .drop = la_drop, .drain = la_drain, .close = la_close};
            return a;
        }
        dlclose(lib);
        a->lib = NULL;
    }
    if (access("/dev/snd/pcmC0D0p", R_OK | W_OK) == 0) {
        a->mode = 2;
        a->host = (HostAudio){.ctx = a, .open = la_open, .write = la_write, .drop = la_drop, .drain = la_drain, .close = la_close};
        return a;
    }
    free(a);
    if (why && why_cap) snprintf(why, why_cap, "host libasound.so.2 / libpulse-simple.so.0 / /dev/snd/pcmC0D0p not available");
    return NULL;
}

void linux_audio_stop(LinuxAudio *a) {
    if (!a) return;
    for (int i = 0; i < LINUX_AUDIO_MAX_STREAMS; ++i)
        if (a->streams[i].in_use) la_close(a, (uint32_t)(i + 1));
    if (a->lib) dlclose(a->lib);
    free(a);
}

const HostAudio *linux_audio_host(LinuxAudio *a) { return a ? &a->host : NULL; }
