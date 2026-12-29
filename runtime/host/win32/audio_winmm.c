// Windows WinMM (winmm.dll) HostAudio backend for /dev/dsp, dynamically loaded via LoadLibraryA.
#include "host/win32/audio_winmm.h"
#include "core/linux_errno.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    WM_BUFFERS = 32, // twice HOST_AUDIO_AHEAD, as a small write takes a whole one
    WM_BUF_BYTES = 4096,
    WM_MAX_STREAMS = 8,
};

typedef MMRESULT (WINAPI *WaveOutOpenFn)(LPHWAVEOUT, UINT, LPCWAVEFORMATEX, DWORD_PTR, DWORD_PTR, DWORD);
typedef MMRESULT (WINAPI *WaveOutPrepareFn)(HWAVEOUT, LPWAVEHDR, UINT);
typedef MMRESULT (WINAPI *WaveOutWriteFn)(HWAVEOUT, LPWAVEHDR, UINT);
typedef MMRESULT (WINAPI *WaveOutUnprepareFn)(HWAVEOUT, LPWAVEHDR, UINT);
typedef MMRESULT (WINAPI *WaveOutResetFn)(HWAVEOUT);
typedef MMRESULT (WINAPI *WaveOutCloseFn)(HWAVEOUT);

typedef struct {
    int in_use;
    HWAVEOUT handle;
    HANDLE event;
    WAVEHDR hdrs[WM_BUFFERS];
    unsigned char data[WM_BUFFERS][WM_BUF_BYTES];
    int next_buf;
} Win32AudioStream;

struct Win32Audio {
    HMODULE lib;
    WaveOutOpenFn wave_open;
    WaveOutPrepareFn wave_prepare;
    WaveOutWriteFn wave_write;
    WaveOutUnprepareFn wave_unprepare;
    WaveOutResetFn wave_reset;
    WaveOutCloseFn wave_close;
    Win32AudioStream streams[WM_MAX_STREAMS];
    HostAudio host;
};

static int64_t wm_open(void *ctx, uint32_t sample_rate, uint32_t channels, uint32_t bits) {
    Win32Audio *a = ctx;
    if (bits != 16 || (channels != 1 && channels != 2)) return -LINUX_EINVAL;
    int slot = -1;
    for (int i = 0; i < WM_MAX_STREAMS; ++i)
        if (!a->streams[i].in_use) { slot = i; break; }
    if (slot < 0) return -LINUX_EMFILE;
    Win32AudioStream *s = &a->streams[slot];
    memset(s, 0, sizeof(*s));
    s->event = CreateEventA(NULL, FALSE, FALSE, NULL);
    if (!s->event) return -LINUX_ENOMEM;

    WAVEFORMATEX wf;
    memset(&wf, 0, sizeof(wf));
    wf.wFormatTag = WAVE_FORMAT_PCM;
    wf.nChannels = (WORD)channels;
    wf.nSamplesPerSec = sample_rate;
    wf.wBitsPerSample = (WORD)bits;
    wf.nBlockAlign = (WORD)(channels * (bits / 8));
    wf.nAvgBytesPerSec = sample_rate * wf.nBlockAlign;

    if (a->wave_open(&s->handle, WAVE_MAPPER, &wf, (DWORD_PTR)s->event, 0, CALLBACK_EVENT) != MMSYSERR_NOERROR) {
        CloseHandle(s->event);
        memset(s, 0, sizeof(*s));
        return -LINUX_EIO;
    }
    s->in_use = 1;
    return (int64_t)(slot + 1);
}

static int64_t wm_write(void *ctx, uint32_t stream, const void *pcm, size_t bytes) {
    Win32Audio *a = ctx;
    if (stream == 0 || stream > WM_MAX_STREAMS) return -LINUX_EBADF;
    Win32AudioStream *s = &a->streams[stream - 1];
    if (!s->in_use || !s->handle) return -LINUX_EBADF;

    const unsigned char *src = pcm;
    size_t done = 0;
    while (done < bytes) {
        WAVEHDR *h = &s->hdrs[s->next_buf];
        while ((h->dwFlags & WHDR_PREPARED) && !(h->dwFlags & WHDR_DONE))
            WaitForSingleObject(s->event, 50);
        if (h->dwFlags & WHDR_PREPARED) a->wave_unprepare(s->handle, h, sizeof(*h));

        size_t chunk = bytes - done;
        if (chunk > WM_BUF_BYTES) chunk = WM_BUF_BYTES;
        memcpy(s->data[s->next_buf], src + done, chunk);
        memset(h, 0, sizeof(*h));
        h->lpData = (LPSTR)s->data[s->next_buf];
        h->dwBufferLength = (DWORD)chunk;
        if (a->wave_prepare(s->handle, h, sizeof(*h)) != MMSYSERR_NOERROR ||
            a->wave_write(s->handle, h, sizeof(*h)) != MMSYSERR_NOERROR)
            return done ? (int64_t)done : -LINUX_EIO;
        s->next_buf = (s->next_buf + 1) % WM_BUFFERS;
        done += chunk;
    }
    return (int64_t)done;
}

// Every buffer is done at once, and the device plays on.
static void wm_drop(void *ctx, uint32_t stream) {
    Win32Audio *a = ctx;
    if (stream == 0 || stream > WM_MAX_STREAMS) return;
    Win32AudioStream *s = &a->streams[stream - 1];
    if (s->in_use && s->handle && a->wave_reset) a->wave_reset(s->handle);
}

static void wm_drain(void *ctx, uint32_t stream) {
    Win32Audio *a = ctx;
    if (stream == 0 || stream > WM_MAX_STREAMS) return;
    Win32AudioStream *s = &a->streams[stream - 1];
    if (!s->in_use || !s->handle) return;
    for (int i = 0; i < WM_BUFFERS; ++i) {
        while ((s->hdrs[i].dwFlags & WHDR_PREPARED) && !(s->hdrs[i].dwFlags & WHDR_DONE))
            WaitForSingleObject(s->event, 50);
        if (s->hdrs[i].dwFlags & WHDR_PREPARED) a->wave_unprepare(s->handle, &s->hdrs[i], sizeof(WAVEHDR));
    }
}

static void wm_close(void *ctx, uint32_t stream) {
    Win32Audio *a = ctx;
    if (stream == 0 || stream > WM_MAX_STREAMS) return;
    Win32AudioStream *s = &a->streams[stream - 1];
    if (!s->in_use) return;
    if (s->handle) {
        if (a->wave_reset) a->wave_reset(s->handle);
        for (int i = 0; i < WM_BUFFERS; ++i)
            if (s->hdrs[i].dwFlags & WHDR_PREPARED) a->wave_unprepare(s->handle, &s->hdrs[i], sizeof(WAVEHDR));
        a->wave_close(s->handle);
    }
    if (s->event) CloseHandle(s->event);
    memset(s, 0, sizeof(*s));
}

Win32Audio *win32_audio_start(char *why, size_t why_cap) {
    HMODULE lib = LoadLibraryA("winmm.dll");
    if (!lib) {
        if (why && why_cap) snprintf(why, why_cap, "winmm.dll not available");
        return NULL;
    }
    Win32Audio *a = calloc(1, sizeof(*a));
    if (!a) { FreeLibrary(lib); return NULL; }
    a->lib = lib;
#define SYM(f, n) do { FARPROC _p = GetProcAddress(lib, n); memcpy(&a->f, &_p, sizeof(_p)); } while (0)
    SYM(wave_open, "waveOutOpen"); SYM(wave_prepare, "waveOutPrepareHeader");
    SYM(wave_write, "waveOutWrite"); SYM(wave_unprepare, "waveOutUnprepareHeader");
    SYM(wave_reset, "waveOutReset"); SYM(wave_close, "waveOutClose");
#undef SYM
    if (!a->wave_open || !a->wave_prepare || !a->wave_write || !a->wave_unprepare || !a->wave_close) {
        if (why && why_cap) snprintf(why, why_cap, "winmm.dll missing waveOut symbols");
        win32_audio_stop(a);
        return NULL;
    }
    a->host = (HostAudio){.ctx = a, .open = wm_open, .write = wm_write, .drop = wm_drop, .drain = wm_drain, .close = wm_close};
    return a;
}

void win32_audio_stop(Win32Audio *a) {
    if (!a) return;
    for (int i = 0; i < WM_MAX_STREAMS; ++i)
        if (a->streams[i].in_use) wm_close(a, (uint32_t)(i + 1));
    if (a->lib) FreeLibrary(a->lib);
    free(a);
}

const HostAudio *win32_audio_host(Win32Audio *a) { return a ? &a->host : NULL; }
