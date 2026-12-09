// WebAssembly host audio: forwards /dev/dsp PCM writes to JS (embed/js/vmia.mjs -> WebAudio).
#include "host/wasm/audio.h"
#include "core/linux_errno.h"

#include <stdint.h>

#define WASM_IMPORT(name) __attribute__((import_module("vmia"), import_name(name)))

WASM_IMPORT("audio_open") int32_t wasm_audio_open(uint32_t sample_rate, uint32_t channels, uint32_t bits);
WASM_IMPORT("audio_write") int32_t wasm_audio_write(uint32_t stream, const void *pcm, uint32_t bytes);
WASM_IMPORT("audio_close") void wasm_audio_close(uint32_t stream);

static int64_t cb_open(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits) {
    (void)ctx;
    int32_t id = wasm_audio_open(sample_rate, channels, bits);
    return id > 0 ? (int64_t)id : -LINUX_ENODEV;
}

static int64_t cb_write(void *ctx, uint32_t stream, const void *pcm, size_t bytes) {
    (void)ctx;
    if (bytes > 0x7fffffffu) bytes = 0x7fffffffu;
    int32_t n = wasm_audio_write(stream, pcm, (uint32_t)bytes);
    return n >= 0 ? (int64_t)n : -LINUX_EIO;
}

static void cb_close(void *ctx, uint32_t stream) {
    (void)ctx;
    wasm_audio_close(stream);
}

const HostAudio *wasm_audio_host(void) {
    static const HostAudio host = {
        .open = cb_open,
        .write = cb_write,
        .close = cb_close,
    };
    return &host;
}
