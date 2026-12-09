/* Windows x64 live backend probe for WinMM audio (winmm.dll) and WGL GPU (opengl32.dll).
 * Runs under native Windows or Wine/CrossOver with zero VM. */
#include "host/gles/gles_proto.h"
#include "host/gles/host_gles.h"
#include "host/win32/audio_winmm.h"
#include "host/win32/gles_wgl.h"

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int main(void) {
    char why[160] = {0};

    /* 1. WinMM audio playback */
    Win32Audio *wa = win32_audio_start(why, sizeof(why));
    if (!wa) {
        fprintf(stderr, "WIN32_AUDIO_FAIL: %s\n", why);
        return 1;
    }
    const HostAudio *ah = win32_audio_host(wa);
    int64_t sid = ah->open(ah->ctx, 48000, 2, 16);
    if (sid <= 0) {
        fprintf(stderr, "WIN32_AUDIO_OPEN_FAIL: %lld\n", (long long)sid);
        win32_audio_stop(wa);
        return 1;
    }
    int16_t pcm[4800 * 2];
    for (int i = 0; i < 4800; ++i) {
        double t = (double)i / 48000.0;
        int16_t v = (int16_t)(0.12 * 32767.0 * sin(2.0 * 3.141592653589793 * 440.0 * t));
        pcm[i * 2] = v;
        pcm[i * 2 + 1] = v;
    }
    int64_t wr = ah->write(ah->ctx, (uint32_t)sid, pcm, sizeof(pcm));
    ah->drain(ah->ctx, (uint32_t)sid);
    ah->close(ah->ctx, (uint32_t)sid);
    win32_audio_stop(wa);
    if (wr != (int64_t)sizeof(pcm)) {
        fprintf(stderr, "WIN32_AUDIO_SHORT_WRITE: %lld\n", (long long)wr);
        return 1;
    }
    printf("WIN32_AUDIO_OK: played %lld bytes via winmm.dll\n", (long long)wr);

    /* 2. WGL GPU capset 25 command stream */
    Win32Gles *wg = win32_gles_start(why, sizeof(why));
    if (!wg) {
        fprintf(stderr, "WIN32_WGL_FAIL: %s\n", why);
        return 1;
    }
    const HostGpu *gh = win32_gles_gpu(wg);
    if (gh->context_create(gh->ctx, 1, HOST_GPU_CAPSET_GLES, "matrix") != 0) {
        fprintf(stderr, "WIN32_WGL_CTX_FAIL\n");
        win32_gles_stop(wg);
        return 1;
    }
    unsigned char reply[4096] = {0};
    HostGpuResource rinfo = {0};
    gh->resource_create(gh->ctx, 1, &rinfo, reply, sizeof(reply));

    unsigned char cmd[64];
    size_t off = 0;
    uint32_t hdr[2];
    hdr[0] = GLES_OP_SET_REPLY_BLOB; hdr[1] = 12;
    memcpy(cmd + off, hdr, 8); off += 8;
    uint32_t res_id = 1;
    memcpy(cmd + off, &res_id, 4); off += 4;
    hdr[0] = GLES_OP_GET_STRING; hdr[1] = 12;
    memcpy(cmd + off, hdr, 8); off += 8;
    uint32_t pname = 0x1F01u; /* GL_RENDERER */
    memcpy(cmd + off, &pname, 4); off += 4;

    int sr = gh->submit(gh->ctx, 1, cmd, (uint32_t)off, 1);
    uint32_t rlen = 0;
    memcpy(&rlen, reply, 4);
    gh->context_destroy(gh->ctx, 1);
    win32_gles_stop(wg);
    if (sr != 0 || rlen == 0 || rlen >= sizeof(reply) - 4) {
        fprintf(stderr, "WIN32_WGL_SUBMIT_FAIL: sr=%d rlen=%u\n", sr, rlen);
        return 1;
    }
    printf("WIN32_WGL_OK: renderer='%.*s'\n", (int)rlen, (const char *)(reply + 4));
    return 0;
}
