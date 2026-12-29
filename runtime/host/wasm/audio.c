// WebAssembly host audio: the guest's sound goes to JavaScript (embed/js/audio.mjs), which passes it on
// to whoever plays it (the browser page's mixer, embed/web/mixer.mjs).
#include "host/wasm/audio.h"
#include "core/linux_errno.h"

#include <stdint.h>

#define WASM_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))

WASM_IMPORT("audio_open") int32_t wasm_audio_open(uint32_t order, uint32_t stream, uint32_t rate, uint32_t channels);
WASM_IMPORT("audio_write") int32_t wasm_audio_write(uint32_t order, uint32_t stream, const void *pcm, uint32_t bytes);
WASM_IMPORT("audio_drop") void wasm_audio_drop(uint32_t order, uint32_t stream);
WASM_IMPORT("audio_close") void wasm_audio_close(uint32_t order, uint32_t stream);

// How late a page plays (HostAudio.lead_ms). The guest shares its worker with the kernel and the
// translator, and a slice of either takes some milliseconds, now and then tens of them; Wine keeps
// 40 ms in the device by itself.
enum { LEAD_MS = 50 };

// The calls so far, which the player puts in order (embed/js/audio.mjs), and the streams. The
// instance's sound makes one call at a time (core/audio/audio.c), on whichever worker.
static struct { uint32_t calls, streams; } audio;

static int64_t cb_open(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits) {
    (void)ctx;
    if (bits != 16) return -LINUX_EINVAL;
    if (wasm_audio_open(audio.calls, audio.streams + 1, sample_rate, channels)) return -LINUX_ENODEV;
    ++audio.calls;
    return ++audio.streams;
}

static int64_t cb_write(void *ctx, uint32_t stream, const void *pcm, size_t bytes) {
    (void)ctx;
    if (bytes > 0x7fffffffu) bytes = 0x7fffffffu;
    if (wasm_audio_write(audio.calls, stream, pcm, (uint32_t)bytes)) return -LINUX_EIO;
    ++audio.calls;
    return (int64_t)bytes;
}

static void cb_drop(void *ctx, uint32_t stream) {
    (void)ctx;
    wasm_audio_drop(audio.calls++, stream);
}

static void cb_close(void *ctx, uint32_t stream) {
    (void)ctx;
    wasm_audio_close(audio.calls++, stream);
}

const HostAudio *wasm_audio_host(void) {
    static const HostAudio host = {
        .open = cb_open,
        .write = cb_write,
        .lead_ms = LEAD_MS,
        .drop = cb_drop,
        .close = cb_close,
    };
    return &host;
}
