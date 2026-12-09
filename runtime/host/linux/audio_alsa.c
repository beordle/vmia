// Linux host audio backend via dlopen: tries ALSA (libasound.so.2) first, then PulseAudio (libpulse-simple.so.0).
#include "host/linux/audio_alsa.h"
#include "core/linux_errno.h"

#include <dlfcn.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    LINUX_AUDIO_MAX_STREAMS = 8,
    SND_PCM_STREAM_PLAYBACK = 0,
    SND_PCM_FORMAT_S16_LE = 2,
    SND_PCM_ACCESS_RW_INTERLEAVED = 3,
    PA_STREAM_PLAYBACK = 1,
    PA_SAMPLE_S16LE = 3,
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
    uint32_t frame_bytes;
} LinuxAudioStream;

struct LinuxAudio {
    void *lib;
    int is_pulse;
    SndPcmOpenFn alsa_open;
    SndPcmSetParamsFn alsa_set_params;
    SndPcmWriteiFn alsa_writei;
    SndPcmPrepareFn alsa_prepare;
    SndPcmDrainFn alsa_drain;
    SndPcmCloseFn alsa_close;
    PaSimpleNewFn pa_new;
    PaSimpleWriteFn pa_write;
    PaSimpleDrainFn pa_drain;
    PaSimpleFreeFn pa_free;
    LinuxAudioStream streams[LINUX_AUDIO_MAX_STREAMS];
    HostAudio host;
};

static int64_t la_open(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits) {
    LinuxAudio *a = ctx;
    if (bits != 16 || (channels != 1 && channels != 2)) return -LINUX_EINVAL;
    int slot = -1;
    for (int i = 0; i < LINUX_AUDIO_MAX_STREAMS; ++i)
        if (!a->streams[i].in_use) { slot = i; break; }
    if (slot < 0) return -LINUX_EMFILE;
    LinuxAudioStream *s = &a->streams[slot];
    s->frame_bytes = channels * 2;
    if (a->is_pulse) {
        PaSampleSpec spec = {.format = PA_SAMPLE_S16LE, .rate = sample_rate, .channels = (uint8_t)channels};
        int err = 0;
        s->handle = a->pa_new(NULL, "vmia", PA_STREAM_PLAYBACK, NULL, "guest", &spec, NULL, NULL, &err);
        if (!s->handle) return -LINUX_EIO;
    } else {
        if (a->alsa_open(&s->handle, "default", SND_PCM_STREAM_PLAYBACK, 0) < 0 || !s->handle)
            return -LINUX_EIO;
        if (a->alsa_set_params(s->handle, SND_PCM_FORMAT_S16_LE, SND_PCM_ACCESS_RW_INTERLEAVED,
                               channels, sample_rate, 1, 50000) < 0) {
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
    if (!s->in_use || !s->handle) return -LINUX_EBADF;
    if (a->is_pulse) {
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
    return wr < 0 ? -LINUX_EIO : (int64_t)((size_t)wr * s->frame_bytes);
}

static void la_drain(void *ctx, uint32_t stream) {
    LinuxAudio *a = ctx;
    if (stream == 0 || stream > LINUX_AUDIO_MAX_STREAMS) return;
    LinuxAudioStream *s = &a->streams[stream - 1];
    if (!s->in_use || !s->handle) return;
    if (a->is_pulse && a->pa_drain) { int err = 0; a->pa_drain(s->handle, &err); }
    else if (!a->is_pulse && a->alsa_drain) a->alsa_drain(s->handle);
}

static void la_close(void *ctx, uint32_t stream) {
    LinuxAudio *a = ctx;
    if (stream == 0 || stream > LINUX_AUDIO_MAX_STREAMS) return;
    LinuxAudioStream *s = &a->streams[stream - 1];
    if (!s->in_use) return;
    if (s->handle) {
        if (a->is_pulse) a->pa_free(s->handle);
        else a->alsa_close(s->handle);
    }
    memset(s, 0, sizeof(*s));
}

LinuxAudio *linux_audio_start(char *why, size_t why_cap) {
    LinuxAudio *a = calloc(1, sizeof(*a));
    if (!a) return NULL;
    void *lib = dlopen("libasound.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (lib) {
        a->lib = lib;
#define SYM(f, n) do { void *_p = dlsym(lib, n); memcpy(&a->f, &_p, sizeof(_p)); } while (0)
        SYM(alsa_open, "snd_pcm_open"); SYM(alsa_set_params, "snd_pcm_set_params");
        SYM(alsa_writei, "snd_pcm_writei"); SYM(alsa_prepare, "snd_pcm_prepare");
        SYM(alsa_drain, "snd_pcm_drain"); SYM(alsa_close, "snd_pcm_close");
#undef SYM
        if (a->alsa_open && a->alsa_set_params && a->alsa_writei && a->alsa_close) {
            a->host = (HostAudio){.ctx = a, .open = la_open, .write = la_write, .drain = la_drain, .close = la_close};
            return a;
        }
        dlclose(lib);
        a->lib = NULL;
    }
    lib = dlopen("libpulse-simple.so.0", RTLD_LAZY | RTLD_LOCAL);
    if (lib) {
        a->lib = lib;
        a->is_pulse = 1;
#define SYM(f, n) do { void *_p = dlsym(lib, n); memcpy(&a->f, &_p, sizeof(_p)); } while (0)
        SYM(pa_new, "pa_simple_new"); SYM(pa_write, "pa_simple_write");
        SYM(pa_drain, "pa_simple_drain"); SYM(pa_free, "pa_simple_free");
#undef SYM
        if (a->pa_new && a->pa_write && a->pa_free) {
            a->host = (HostAudio){.ctx = a, .open = la_open, .write = la_write, .drain = la_drain, .close = la_close};
            return a;
        }
        dlclose(lib);
    }
    free(a);
    if (why && why_cap) snprintf(why, why_cap, "host libasound.so.2 / libpulse-simple.so.0 not available");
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
