#include "audio.h"

#include "core/errno_map.h"
#include "core/event/shared_pipe.h"
#include "core/fs/kernfs.h"
#include "core/fs/tmpfs.h"

#include <mmsystem.h>
#include <stdio.h>

enum { RATE = 48000, MONO_BYTES = RATE / 100 * 2, STEREO_BYTES = MONO_BYTES * 2, QUEUE = 4 };

// Matches the shared PulseAudio pipe configuration. Paths are relative to the instance tmpfs.
static const char output_path[] = ".vmia-audio/output";
static const char input_path[] = ".vmia-audio/input";
static const char capture_marker[] = ".vmia-audio/recording";

typedef struct {
    WAVEHDR header;
    char data[STEREO_BYTES];
    DWORD pending;
} AudioBuffer;

static struct {
    KernelTmpFs tmp;
    HANDLE stop, thread;
    int stats;
    GuestFdResource output, input;
    HWAVEOUT speaker;
    HWAVEIN microphone;
    AudioBuffer play[QUEUE], record[QUEUE];
    ULONGLONG output_retry, input_retry, last_play;
    uint64_t played, captured;
    unsigned next_play, next_record;
} audio;

static WAVEFORMATEX format(WORD channels) {
    WORD frame = (WORD)(channels * 2);
    return (WAVEFORMATEX){.wFormatTag = WAVE_FORMAT_PCM, .nChannels = channels, .nSamplesPerSec = RATE,
                          .nAvgBytesPerSec = RATE * frame, .nBlockAlign = frame, .wBitsPerSample = 16};
}

static void close_fifo(GuestFdResource *file) {
    if (file->ops) guest_resource_close(*file);
    *file = (GuestFdResource){0};
}

static void open_fifo(GuestFdResource *file, const char *name, unsigned direction) {
    if (file->ops) return;
    KernelOpened opened;
    if (kernel_tmpfs_ops.open(&audio.tmp, (KernelFsNode){0}, name, direction | KOPEN_NONBLOCK | KOPEN_NOFOLLOW,
                              0, &opened)) return;
    KernelObjectId id;
    if (kernel_shared_fifo_file_id(&opened.resource, &id)) *file = opened.resource;
    else kernel_opened_release(&opened);
}

static void retire_playback(void) {
    if (!audio.speaker) return;
    waveOutReset(audio.speaker);
    for (unsigned i = 0; i < QUEUE; ++i)
        if (audio.play[i].header.dwFlags & WHDR_PREPARED)
            waveOutUnprepareHeader(audio.speaker, &audio.play[i].header, sizeof(WAVEHDR));
    waveOutClose(audio.speaker);
    audio.speaker = NULL;
    audio.next_play = 0;
    for (unsigned i = 0; i < QUEUE; ++i) {
        audio.play[i].header = (WAVEHDR){0};
        audio.play[i].pending = 0;
    }
}

static void retire_capture(void) {
    close_fifo(&audio.input);
    if (!audio.microphone) return;
    waveInReset(audio.microphone);
    for (unsigned i = 0; i < QUEUE; ++i)
        if (audio.record[i].header.dwFlags & WHDR_PREPARED)
            waveInUnprepareHeader(audio.microphone, &audio.record[i].header, sizeof(WAVEHDR));
    waveInClose(audio.microphone);
    audio.microphone = NULL;
    audio.next_record = 0;
    for (unsigned i = 0; i < QUEUE; ++i) audio.record[i].header = (WAVEHDR){0};
}

static BOOL open_speaker(void) {
    WAVEFORMATEX pcm = format(2);
    HWAVEOUT speaker;
    if (waveOutOpen(&speaker, WAVE_MAPPER, &pcm, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) return FALSE;
    audio.speaker = speaker;
    for (unsigned i = 0; i < QUEUE; ++i) {
        AudioBuffer *buffer = &audio.play[i];
        buffer->header = (WAVEHDR){.lpData = buffer->data, .dwBufferLength = sizeof(buffer->data)};
        if (waveOutPrepareHeader(audio.speaker, &buffer->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) return FALSE;
    }
    return TRUE;
}

static BOOL open_microphone(void) {
    WAVEFORMATEX pcm = format(1);
    HWAVEIN microphone;
    if (waveInOpen(&microphone, WAVE_MAPPER, &pcm, 0, 0, CALLBACK_NULL) != MMSYSERR_NOERROR) return FALSE;
    audio.microphone = microphone;
    for (unsigned i = 0; i < QUEUE; ++i) {
        AudioBuffer *buffer = &audio.record[i];
        buffer->header = (WAVEHDR){.lpData = buffer->data, .dwBufferLength = MONO_BYTES};
        if (waveInPrepareHeader(audio.microphone, &buffer->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR ||
            waveInAddBuffer(audio.microphone, &buffer->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) return FALSE;
    }
    return waveInStart(audio.microphone) == MMSYSERR_NOERROR;
}

static void pump_playback(ULONGLONG now) {
    if (now < audio.output_retry) return;
    for (unsigned i = 0; i < QUEUE; ++i) {
        AudioBuffer *buffer = &audio.play[i];
        if (buffer->header.dwFlags & WHDR_DONE) {
            audio.played += buffer->pending;
            buffer->pending = 0;
        }
    }
    open_fifo(&audio.output, output_path, KOPEN_RDONLY);
    if (!audio.output.ops) {
        if (audio.speaker && now - audio.last_play >= 1000) retire_playback();
        return;
    }
    for (unsigned i = 0; i < QUEUE; ++i) {
        AudioBuffer *buffer = &audio.play[audio.next_play];
        if (buffer->header.dwFlags & WHDR_INQUEUE) return;
        int64_t count = kernel_file_read(audio.output, buffer->data, sizeof(buffer->data), NULL);
        if (count <= 0) {
            if (count != -LINUX_EAGAIN) close_fifo(&audio.output);
            if (audio.speaker && now - audio.last_play >= 1000) retire_playback();
            return;
        }
        if ((!audio.speaker && !open_speaker()) || count % 4) goto retry;
        buffer->header.dwBufferLength = (DWORD)count;
        if (waveOutWrite(audio.speaker, &buffer->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) goto retry;
        buffer->pending = (DWORD)count;
        audio.last_play = now;
        audio.next_play = (audio.next_play + 1) % QUEUE;
    }
    return;

retry:
    retire_playback();
    audio.output_retry = now + 500;
}

static void pump_capture(ULONGLONG now) {
    KernelStat status;
    if (kernel_tmpfs_ops.stat(&audio.tmp, (KernelFsNode){0}, capture_marker, 1, &status) ||
        kernel_dirent_type(status.mode) != KERNEL_DT_REG) {
        retire_capture();
        return;
    }
    if (now < audio.input_retry) return;
    open_fifo(&audio.input, input_path, KOPEN_WRONLY);
    if (!audio.input.ops) return;
    if (!audio.microphone && !open_microphone()) goto retry;
    for (unsigned i = 0; i < QUEUE; ++i) {
        WAVEHDR *header = &audio.record[audio.next_record].header;
        if (!(header->dwFlags & WHDR_DONE)) return;
        int64_t count = kernel_file_write(audio.input, header->lpData, header->dwBytesRecorded, NULL);
        if (count > 0) audio.captured += (uint64_t)count;
        if (count < 0 && count != -LINUX_EAGAIN) goto retry;
        if (waveInAddBuffer(audio.microphone, header, sizeof(*header)) != MMSYSERR_NOERROR) goto retry;
        audio.next_record = (audio.next_record + 1) % QUEUE;
    }
    return;

retry:
    retire_capture();
    audio.input_retry = now + 500;
}

static DWORD WINAPI audio_main(void *argument) {
    (void)argument;
    while (WaitForSingleObject(audio.stop, 5) == WAIT_TIMEOUT) {
        ULONGLONG now = GetTickCount64();
        pump_playback(now);
        pump_capture(now);
    }
    retire_capture();
    retire_playback();
    close_fifo(&audio.output);
    return 0;
}

DWORD windows_audio_start(struct Instance *instance, int stats) {
    if (kernel_tmpfs_attach(&audio.tmp, instance, "/tmp")) return ERROR_INVALID_DATA;
    audio.stats = stats;
    audio.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!audio.stop) {
        DWORD error = GetLastError();
        kernel_tmpfs_process_exit(&audio.tmp);
        return error;
    }
    audio.thread = CreateThread(NULL, 0, audio_main, NULL, 0, NULL);
    if (audio.thread) return ERROR_SUCCESS;
    DWORD error = GetLastError();
    CloseHandle(audio.stop);
    kernel_tmpfs_process_exit(&audio.tmp);
    return error;
}

void windows_audio_stop(void) {
    if (!audio.thread) return;
    SetEvent(audio.stop);
    WaitForSingleObject(audio.thread, INFINITE);
    CloseHandle(audio.thread);
    CloseHandle(audio.stop);
    if (audio.stats)
        fprintf(stderr, "elfrun audio: played_bytes=%llu captured_bytes=%llu\n",
                (unsigned long long)audio.played, (unsigned long long)audio.captured);
    kernel_tmpfs_process_exit(&audio.tmp);
    audio.thread = NULL;
}
