// macOS / iOS AudioToolbox (AudioQueue) HostAudio backend loaded via dlopen.
#include "host/darwin/audio_aq.h"
#include "core/linux_errno.h"

#include <dlfcn.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

enum {
    AQ_BUFFERS = 32, // a bit each in free_mask; twice HOST_AUDIO_AHEAD, as a small write takes a whole one
    AQ_BUF_BYTES = 4096,
    AQ_INPUT_BUFFERS = 8,
    AQ_MAX_STREAMS = 8,
    AQ_INPUT_RING_BYTES = 65536,
    AUDIO_FORMAT_LINEAR_PCM = 0x6C70636Du, // 'lpcm'
    AUDIO_FORMAT_FLAG_IS_SIGNED_INT = 4u,
    AUDIO_FORMAT_FLAG_IS_PACKED = 8u,
};

typedef struct {
    double mSampleRate;
    uint32_t mFormatID;
    uint32_t mFormatFlags;
    uint32_t mBytesPerPacket;
    uint32_t mFramesPerPacket;
    uint32_t mBytesPerFrame;
    uint32_t mChannelsPerFrame;
    uint32_t mBitsPerChannel;
    uint32_t mReserved;
} AqStreamBasicDesc;

typedef struct AqBuffer {
    uint32_t mAudioDataBytesCapacity;
    void *mAudioData;
    uint32_t mAudioDataByteSize;
    void *mUserData;
    uint32_t mPacketDescriptionCapacity;
    void *mPacketDescriptions;
    uint32_t mPacketDescriptionCount;
} AqBuffer;

typedef void *AqRef;
typedef void (*AqOutputCb)(void *user, AqRef aq, AqBuffer *buf);
typedef void (*AqInputCb)(void *user, AqRef aq, AqBuffer *buf, const void *start_time, uint32_t num_packets,
                          const void *packet_desc);

typedef int32_t (*AqNewOutputFn)(const AqStreamBasicDesc *, AqOutputCb, void *, void *, void *, uint32_t, AqRef *);
typedef int32_t (*AqNewInputFn)(const AqStreamBasicDesc *, AqInputCb, void *, void *, void *, uint32_t, AqRef *);
typedef int32_t (*AqAllocBufFn)(AqRef, uint32_t, AqBuffer **);
typedef int32_t (*AqEnqueueBufFn)(AqRef, AqBuffer *, uint32_t, const void *);
typedef int32_t (*AqStartFn)(AqRef, const void *);
typedef int32_t (*AqStopFn)(AqRef, uint8_t);
typedef int32_t (*AqDisposeFn)(AqRef, uint8_t);
typedef int32_t (*AqResetFn)(AqRef);

typedef struct {
    int in_use;
    int null_mode;
    AqRef queue;
    AqBuffer *bufs[AQ_BUFFERS];
    uint32_t free_mask;
    int inflight;
    int started;
    pthread_mutex_t lock;
    pthread_cond_t cond;
} AqStream;

typedef struct {
    int in_use;
    int null_mode;
    int closing;
    AqRef queue;
    AqBuffer *bufs[AQ_INPUT_BUFFERS];
    unsigned char ring[AQ_INPUT_RING_BYTES];
    size_t read_pos;
    size_t write_pos;
    size_t buffered;
    pthread_mutex_t lock;
    pthread_cond_t cond;
    struct DarwinAudio *owner;
} AqInputStream;

struct DarwinAudio {
    pid_t owner_pid;
    void *lib;
    AqNewOutputFn new_output;
    AqNewInputFn new_input;
    AqAllocBufFn alloc_buf;
    AqEnqueueBufFn enqueue_buf;
    AqStartFn start;
    AqStopFn stop;
    AqDisposeFn dispose;
    AqResetFn reset;
    AqStream streams[AQ_MAX_STREAMS];
    AqInputStream inputs[AQ_MAX_STREAMS];
    HostAudio host;
};

static void aq_callback(void *user, AqRef aq, AqBuffer *buf) {
    (void)aq;
    AqStream *s = user;
    pthread_mutex_lock(&s->lock);
    for (int i = 0; i < AQ_BUFFERS; ++i) {
        if (s->bufs[i] == buf) {
            s->free_mask |= UINT32_C(1) << i;
            if (s->inflight > 0) --s->inflight;
            break;
        }
    }
    pthread_cond_broadcast(&s->cond);
    pthread_mutex_unlock(&s->lock);
}

static int64_t aq_open(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits) {
    DarwinAudio *a = ctx;
    if (bits != 16 || (channels != 1 && channels != 2)) return -LINUX_EINVAL;
    int slot = -1;
    for (int i = 0; i < AQ_MAX_STREAMS; ++i) {
        if (!a->streams[i].in_use) { slot = i; break; }
    }
    if (slot < 0) return -LINUX_EMFILE;
    AqStream *s = &a->streams[slot];
    memset(s, 0, sizeof(*s));
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    if (getpid() != a->owner_pid) {
        s->null_mode = 1;
        s->in_use = 1;
        return (int64_t)(slot + 1);
    }

    uint32_t frame_bytes = channels * (bits / 8);
    AqStreamBasicDesc desc = {
        .mSampleRate = (double)sample_rate,
        .mFormatID = AUDIO_FORMAT_LINEAR_PCM,
        .mFormatFlags = AUDIO_FORMAT_FLAG_IS_SIGNED_INT | AUDIO_FORMAT_FLAG_IS_PACKED,
        .mBytesPerPacket = frame_bytes,
        .mFramesPerPacket = 1,
        .mBytesPerFrame = frame_bytes,
        .mChannelsPerFrame = channels,
        .mBitsPerChannel = bits,
    };
    if (a->new_output(&desc, aq_callback, s, NULL, NULL, 0, &s->queue) != 0 || !s->queue) {
        pthread_cond_destroy(&s->cond);
        pthread_mutex_destroy(&s->lock);
        return -LINUX_EIO;
    }
    for (int i = 0; i < AQ_BUFFERS; ++i) {
        if (a->alloc_buf(s->queue, AQ_BUF_BYTES, &s->bufs[i]) != 0 || !s->bufs[i]) {
            a->dispose(s->queue, 1);
            pthread_cond_destroy(&s->cond);
            pthread_mutex_destroy(&s->lock);
            return -LINUX_ENOMEM;
        }
        s->free_mask |= UINT32_C(1) << i;
    }
    s->in_use = 1;
    return (int64_t)(slot + 1);
}

static int cond_wait_timeout_ms(pthread_cond_t *cond, pthread_mutex_t *lock, int ms) {
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    ts.tv_sec += ms / 1000;
    ts.tv_nsec += (long)(ms % 1000) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) {
        ts.tv_sec += 1;
        ts.tv_nsec -= 1000000000L;
    }
    return pthread_cond_timedwait(cond, lock, &ts);
}

static int64_t aq_write(void *ctx, uint32_t stream, const void *pcm, size_t bytes) {
    DarwinAudio *a = ctx;
    if (stream == 0 || stream > AQ_MAX_STREAMS) return -LINUX_EBADF;
    AqStream *s = &a->streams[stream - 1];
    if (!s->in_use) return -LINUX_EBADF;
    if (s->null_mode) return (int64_t)bytes;

    const unsigned char *src = pcm;
    size_t done = 0;
    while (done < bytes) {
        pthread_mutex_lock(&s->lock);
        while (!s->free_mask) {
            if (cond_wait_timeout_ms(&s->cond, &s->lock, 2000) == ETIMEDOUT) {
                pthread_mutex_unlock(&s->lock);
                return done ? (int64_t)done : -LINUX_EIO;
            }
        }
        int idx = 0;
        while (!(s->free_mask & (UINT32_C(1) << idx))) ++idx;
        s->free_mask &= ~(UINT32_C(1) << idx);
        ++s->inflight;
        pthread_mutex_unlock(&s->lock);

        size_t chunk = bytes - done;
        if (chunk > AQ_BUF_BYTES) chunk = AQ_BUF_BYTES;
        AqBuffer *b = s->bufs[idx];
        memcpy(b->mAudioData, src + done, chunk);
        b->mAudioDataByteSize = (uint32_t)chunk;
        if (a->enqueue_buf(s->queue, b, 0, NULL) != 0) {
            pthread_mutex_lock(&s->lock);
            s->free_mask |= UINT32_C(1) << idx;
            if (s->inflight > 0) --s->inflight;
            pthread_mutex_unlock(&s->lock);
            return done ? (int64_t)done : -LINUX_EIO;
        }
        if (!s->started) {
            a->start(s->queue, NULL);
            s->started = 1;
        }
        done += chunk;
    }
    return (int64_t)done;
}

// The queue gives every buffer back through its callback, and plays on.
static void aq_drop(void *ctx, uint32_t stream) {
    DarwinAudio *a = ctx;
    if (stream == 0 || stream > AQ_MAX_STREAMS) return;
    AqStream *s = &a->streams[stream - 1];
    if (s->in_use && s->started && !s->null_mode && a->reset) a->reset(s->queue);
}

static void aq_drain(void *ctx, uint32_t stream) {
    DarwinAudio *a = ctx;
    if (stream == 0 || stream > AQ_MAX_STREAMS) return;
    AqStream *s = &a->streams[stream - 1];
    if (!s->in_use || !s->started || s->null_mode) return;
    pthread_mutex_lock(&s->lock);
    while (s->inflight > 0) {
        if (cond_wait_timeout_ms(&s->cond, &s->lock, 2000) == ETIMEDOUT) break;
    }
    pthread_mutex_unlock(&s->lock);
}

static void aq_close(void *ctx, uint32_t stream) {
    DarwinAudio *a = ctx;
    if (stream == 0 || stream > AQ_MAX_STREAMS) return;
    AqStream *s = &a->streams[stream - 1];
    if (!s->in_use) return;
    if (s->queue) {
        a->stop(s->queue, 1);
        a->dispose(s->queue, 1);
    }
    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->lock);
    memset(s, 0, sizeof(*s));
}

static void aq_input_callback(void *user, AqRef aq, AqBuffer *buf, const void *start_time, uint32_t num_packets,
                              const void *packet_desc) {
    (void)start_time;
    (void)num_packets;
    (void)packet_desc;
    AqInputStream *s = user;
    pthread_mutex_lock(&s->lock);
    if (!s->closing && buf && buf->mAudioData && buf->mAudioDataByteSize) {
        const unsigned char *src = buf->mAudioData;
        size_t len = buf->mAudioDataByteSize;
        if (len > AQ_INPUT_RING_BYTES) {
            src += len - AQ_INPUT_RING_BYTES;
            len = AQ_INPUT_RING_BYTES;
        }
        if (s->buffered + len > AQ_INPUT_RING_BYTES) {
            size_t drop = (s->buffered + len) - AQ_INPUT_RING_BYTES;
            s->read_pos = (s->read_pos + drop) % AQ_INPUT_RING_BYTES;
            s->buffered -= drop;
        }
        size_t first = AQ_INPUT_RING_BYTES - s->write_pos;
        if (first > len) first = len;
        memcpy(s->ring + s->write_pos, src, first);
        if (len > first) memcpy(s->ring, src + first, len - first);
        s->write_pos = (s->write_pos + len) % AQ_INPUT_RING_BYTES;
        s->buffered += len;
        pthread_cond_broadcast(&s->cond);
    }
    int should_requeue = !s->closing && s->owner && s->owner->enqueue_buf;
    pthread_mutex_unlock(&s->lock);
    if (should_requeue && buf) s->owner->enqueue_buf(aq, buf, 0, NULL);
}

static int64_t aq_open_input(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits) {
    DarwinAudio *a = ctx;
    if (!a->new_input) return -LINUX_ENOSYS;
    if (bits != 16 || (channels != 1 && channels != 2)) return -LINUX_EINVAL;
    int slot = -1;
    for (int i = 0; i < AQ_MAX_STREAMS; ++i) {
        if (!a->inputs[i].in_use) { slot = i; break; }
    }
    if (slot < 0) return -LINUX_EMFILE;
    AqInputStream *s = &a->inputs[slot];
    memset(s, 0, sizeof(*s));
    s->owner = a;
    pthread_mutex_init(&s->lock, NULL);
    pthread_cond_init(&s->cond, NULL);
    if (getpid() != a->owner_pid) {
        s->null_mode = 1;
        s->in_use = 1;
        return (int64_t)(slot + 1);
    }

    uint32_t frame_bytes = channels * (bits / 8);
    AqStreamBasicDesc desc = {
        .mSampleRate = (double)sample_rate,
        .mFormatID = AUDIO_FORMAT_LINEAR_PCM,
        .mFormatFlags = AUDIO_FORMAT_FLAG_IS_SIGNED_INT | AUDIO_FORMAT_FLAG_IS_PACKED,
        .mBytesPerPacket = frame_bytes,
        .mFramesPerPacket = 1,
        .mBytesPerFrame = frame_bytes,
        .mChannelsPerFrame = channels,
        .mBitsPerChannel = bits,
    };
    if (a->new_input(&desc, aq_input_callback, s, NULL, NULL, 0, &s->queue) != 0 || !s->queue) {
        pthread_cond_destroy(&s->cond);
        pthread_mutex_destroy(&s->lock);
        return -LINUX_EIO;
    }
    for (int i = 0; i < AQ_INPUT_BUFFERS; ++i) {
        if (a->alloc_buf(s->queue, AQ_BUF_BYTES, &s->bufs[i]) != 0 || !s->bufs[i] ||
            a->enqueue_buf(s->queue, s->bufs[i], 0, NULL) != 0) {
            s->closing = 1;
            a->dispose(s->queue, 1);
            pthread_cond_destroy(&s->cond);
            pthread_mutex_destroy(&s->lock);
            return -LINUX_ENOMEM;
        }
    }
    if (a->start(s->queue, NULL) != 0) {
        s->closing = 1;
        a->dispose(s->queue, 1);
        pthread_cond_destroy(&s->cond);
        pthread_mutex_destroy(&s->lock);
        return -LINUX_EIO;
    }
    s->in_use = 1;
    return (int64_t)(slot + 1);
}

static int64_t aq_read(void *ctx, uint32_t stream, void *pcm, size_t bytes) {
    DarwinAudio *a = ctx;
    if (stream == 0 || stream > AQ_MAX_STREAMS) return -LINUX_EBADF;
    AqInputStream *s = &a->inputs[stream - 1];
    if (!s->in_use) return -LINUX_EBADF;
    if (s->null_mode) return 0;
    unsigned char *dst = pcm;
    pthread_mutex_lock(&s->lock);
    if (!s->buffered) {
        (void)cond_wait_timeout_ms(&s->cond, &s->lock, 20);
    }
    size_t take = s->buffered < bytes ? s->buffered : bytes;
    if (take) {
        size_t first = AQ_INPUT_RING_BYTES - s->read_pos;
        if (first > take) first = take;
        memcpy(dst, s->ring + s->read_pos, first);
        if (take > first) memcpy(dst + first, s->ring, take - first);
        s->read_pos = (s->read_pos + take) % AQ_INPUT_RING_BYTES;
        s->buffered -= take;
    }
    pthread_mutex_unlock(&s->lock);
    return (int64_t)take;
}

static void aq_close_input(void *ctx, uint32_t stream) {
    DarwinAudio *a = ctx;
    if (stream == 0 || stream > AQ_MAX_STREAMS) return;
    AqInputStream *s = &a->inputs[stream - 1];
    if (!s->in_use) return;
    pthread_mutex_lock(&s->lock);
    s->closing = 1;
    pthread_mutex_unlock(&s->lock);
    if (s->queue) {
        a->stop(s->queue, 1);
        a->dispose(s->queue, 1);
    }
    pthread_cond_destroy(&s->cond);
    pthread_mutex_destroy(&s->lock);
    memset(s, 0, sizeof(*s));
}

DarwinAudio *darwin_audio_start(char *why, size_t why_cap) {
    void *lib = dlopen("/System/Library/Frameworks/AudioToolbox.framework/AudioToolbox", RTLD_LAZY | RTLD_LOCAL);
    if (!lib) {
        if (why && why_cap) snprintf(why, why_cap, "AudioToolbox.framework unavailable");
        return NULL;
    }
    DarwinAudio *a = calloc(1, sizeof(*a));
    if (!a) { dlclose(lib); return NULL; }
    a->owner_pid = getpid();
    a->lib = lib;
#define SYM(field, name) do { void *_p = dlsym(lib, name); memcpy(&a->field, &_p, sizeof(_p)); } while (0)
    SYM(new_output, "AudioQueueNewOutput");
    SYM(new_input, "AudioQueueNewInput");
    SYM(alloc_buf, "AudioQueueAllocateBuffer");
    SYM(enqueue_buf, "AudioQueueEnqueueBuffer");
    SYM(start, "AudioQueueStart");
    SYM(stop, "AudioQueueStop");
    SYM(dispose, "AudioQueueDispose");
    SYM(reset, "AudioQueueReset");
#undef SYM
    if (!a->new_output || !a->alloc_buf || !a->enqueue_buf || !a->start || !a->stop || !a->dispose) {
        if (why && why_cap) snprintf(why, why_cap, "AudioQueue symbols missing");
        darwin_audio_stop(a);
        return NULL;
    }
    a->host = (HostAudio){
        .ctx = a,
        .open = aq_open,
        .write = aq_write,
        .drop = aq_drop,
        .drain = aq_drain,
        .close = aq_close,
        .open_input = a->new_input ? aq_open_input : NULL,
        .read = a->new_input ? aq_read : NULL,
        .close_input = a->new_input ? aq_close_input : NULL,
    };
    return a;
}

void darwin_audio_stop(DarwinAudio *a) {
    if (!a) return;
    for (int i = 0; i < AQ_MAX_STREAMS; ++i) {
        if (a->streams[i].in_use) aq_close(a, (uint32_t)(i + 1));
        if (a->inputs[i].in_use) aq_close_input(a, (uint32_t)(i + 1));
    }
    if (a->lib) dlclose(a->lib);
    free(a);
}

const HostAudio *darwin_audio_host(DarwinAudio *a) { return a ? &a->host : NULL; }
