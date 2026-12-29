#include "core/audio/audio.h"

#include "core/host_sync.h"
#include "core/linux_errno.h"

#include <stdlib.h>

struct KernelAudio {
    HostAudio host;
    KernelMutex lock;
};

KernelAudio *kernel_audio_new(const HostAudio *host) {
    if (!host || !host->open || !host->write || !host->close) return NULL;
    KernelAudio *audio = calloc(1, sizeof(*audio));
    if (!audio) return NULL;
    audio->host = *host;
    kernel_mutex_init(&audio->lock);
    return audio;
}

void kernel_audio_free(KernelAudio *audio) {
    if (!audio) return;
    kernel_mutex_destroy(&audio->lock);
    free(audio);
}

const HostAudio *kernel_audio_host(const KernelAudio *audio) { return audio ? &audio->host : NULL; }

static int64_t opened(int64_t stream) { return stream ? stream : -LINUX_EIO; }

int64_t kernel_audio_play(KernelAudio *audio, uint32_t rate, uint32_t channels) {
    kernel_mutex_lock(&audio->lock);
    int64_t stream = audio->host.open(audio->host.ctx, rate, channels, 16);
    kernel_mutex_unlock(&audio->lock);
    return opened(stream);
}

int kernel_audio_write(KernelAudio *audio, uint32_t stream, const void *pcm, size_t bytes) {
    const unsigned char *next = pcm;
    int error = 0;
    kernel_mutex_lock(&audio->lock);
    while (bytes && !error) {
        int64_t taken = audio->host.write(audio->host.ctx, stream, next, bytes);
        if (taken <= 0) {
            error = taken ? (int)taken : -LINUX_EIO;
        } else {
            next += taken;
            bytes -= (size_t)taken;
        }
    }
    kernel_mutex_unlock(&audio->lock);
    return error;
}

void kernel_audio_drop(KernelAudio *audio, uint32_t stream) {
    if (!audio->host.drop) return;
    kernel_mutex_lock(&audio->lock);
    audio->host.drop(audio->host.ctx, stream);
    kernel_mutex_unlock(&audio->lock);
}

void kernel_audio_drain(KernelAudio *audio, uint32_t stream) {
    if (!audio->host.drain) return;
    kernel_mutex_lock(&audio->lock);
    audio->host.drain(audio->host.ctx, stream);
    kernel_mutex_unlock(&audio->lock);
}

void kernel_audio_stop(KernelAudio *audio, uint32_t stream) {
    kernel_mutex_lock(&audio->lock);
    audio->host.close(audio->host.ctx, stream);
    kernel_mutex_unlock(&audio->lock);
}

int64_t kernel_audio_record(KernelAudio *audio, uint32_t rate, uint32_t channels) {
    if (!audio->host.open_input || !audio->host.read) return -LINUX_EPERM;
    kernel_mutex_lock(&audio->lock);
    int64_t stream = audio->host.open_input(audio->host.ctx, rate, channels, 16);
    kernel_mutex_unlock(&audio->lock);
    return opened(stream);
}

int64_t kernel_audio_read(KernelAudio *audio, uint32_t stream, void *pcm, size_t bytes) {
    kernel_mutex_lock(&audio->lock);
    int64_t got = audio->host.read(audio->host.ctx, stream, pcm, bytes);
    kernel_mutex_unlock(&audio->lock);
    return got;
}

void kernel_audio_stop_recording(KernelAudio *audio, uint32_t stream) {
    if (!audio->host.close_input) return;
    kernel_mutex_lock(&audio->lock);
    audio->host.close_input(audio->host.ctx, stream);
    kernel_mutex_unlock(&audio->lock);
}
