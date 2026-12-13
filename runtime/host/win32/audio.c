#include "audio.h"
#include "audio_devices.h"

#include "host/win32/errno_map.h"
#include "core/event/shared_pipe.h"
#include "core/fs/kernfs.h"
#include "core/fs/tmpfs.h"

#include <mmsystem.h>
#include <stdio.h>
#include <string.h>
#include "desktop_api.h"

enum { RATE = 48000, PERIOD_MS = 10, MONO_BYTES = RATE * PERIOD_MS / 1000 * 2,
       STEREO_BYTES = MONO_BYTES * 2, QUEUE = 4 };

// Matches the shared PulseAudio pipe configuration. Paths are relative to the instance tmpfs.
static const char output_path[] = ".vmia-audio/output";
static const char input_path[] = ".vmia-audio/input";
static const char capture_marker[] = ".vmia-audio/recording";

typedef struct {
    WAVEHDR header;
    char data[STEREO_BYTES];
    DWORD pending;
} AudioBuffer;

typedef enum { AUDIO_STOPPED, AUDIO_ATTACHED, AUDIO_DETACHED } AudioRoute;
typedef enum { SET_ROUTE, SELECT_OUTPUT, SELECT_INPUT } AudioOperation;

typedef struct {
    AudioOperation operation;
    AudioRoute route;
    char id[WINDOWS_AUDIO_DEVICE_ID];
} AudioRequest;

// The audio thread owns the WinMM handles. Serialize broker requests until that thread
// acknowledges each route change, without holding this lock across a driver call.
static SRWLOCK requests = SRWLOCK_INIT;
static SRWLOCK route_lock = SRWLOCK_INIT;
static CONDITION_VARIABLE route_changed = CONDITION_VARIABLE_INIT;

static struct {
    KernelTmpFs tmp;
    HANDLE stop, thread;
    int stats;
    GuestFdResource output, input;
    HWAVEOUT speaker;
    HWAVEIN microphone;
    AudioBuffer play[QUEUE], record[QUEUE];
    ULONGLONG output_retry, input_retry, last_play, detached_due;
    uint64_t played, captured, discarded, silence;
    unsigned next_play, next_record;
    char selected[2][WINDOWS_AUDIO_DEVICE_ID]; // indexed by input, owned by the audio thread
    bool running, pending; // route_lock
    AudioRequest request;
    int result;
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
                              0, NULL, &opened)) return;
    KernelObjectId id;
    if (kernel_shared_fifo_file_id(&opened.resource, &id)) *file = opened.resource;
    else kernel_opened_release(&opened);
}

static void retire_playback(void) {
    if (!audio.speaker) return;
    windows_winmm()->waveOutReset(audio.speaker);
    for (unsigned i = 0; i < QUEUE; ++i)
        if (audio.play[i].header.dwFlags & WHDR_PREPARED)
            windows_winmm()->waveOutUnprepareHeader(audio.speaker, &audio.play[i].header, sizeof(WAVEHDR));
    windows_winmm()->waveOutClose(audio.speaker);
    audio.speaker = NULL;
    audio.next_play = 0;
    for (unsigned i = 0; i < QUEUE; ++i) {
        audio.play[i].header = (WAVEHDR){0};
        audio.play[i].pending = 0;
    }
}

static void retire_capture(void) {
    if (!audio.microphone) return;
    windows_winmm()->waveInReset(audio.microphone);
    for (unsigned i = 0; i < QUEUE; ++i)
        if (audio.record[i].header.dwFlags & WHDR_PREPARED)
            windows_winmm()->waveInUnprepareHeader(audio.microphone, &audio.record[i].header, sizeof(WAVEHDR));
    windows_winmm()->waveInClose(audio.microphone);
    audio.microphone = NULL;
    audio.next_record = 0;
    for (unsigned i = 0; i < QUEUE; ++i) audio.record[i].header = (WAVEHDR){0};
}

static bool prepare_speaker(HWAVEOUT speaker) {
    audio.speaker = speaker;
    for (unsigned i = 0; i < QUEUE; ++i) {
        AudioBuffer *buffer = &audio.play[i];
        buffer->header = (WAVEHDR){.lpData = buffer->data, .dwBufferLength = sizeof(buffer->data)};
        if (windows_winmm()->waveOutPrepareHeader(audio.speaker, &buffer->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) return FALSE;
    }
    return TRUE;
}

static bool prepare_microphone(HWAVEIN microphone) {
    audio.microphone = microphone;
    for (unsigned i = 0; i < QUEUE; ++i) {
        AudioBuffer *buffer = &audio.record[i];
        buffer->header = (WAVEHDR){.lpData = buffer->data, .dwBufferLength = MONO_BYTES};
        if (windows_winmm()->waveInPrepareHeader(audio.microphone, &buffer->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR ||
            windows_winmm()->waveInAddBuffer(audio.microphone, &buffer->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) return FALSE;
    }
    return windows_winmm()->waveInStart(audio.microphone) == MMSYSERR_NOERROR;
}

static void report_open(bool input, const char *id, UINT index) {
    if (!audio.stats) return;
    char device[16] = "mapper";
    if (index != WAVE_MAPPER) snprintf(device, sizeof(device), "%u", index);
    fprintf(stderr, "vmia audio: opened direction=%s id=%s index=%s played_bytes=%llu captured_bytes=%llu\n",
            input ? "input" : "output", id, device,
            (unsigned long long)audio.played, (unsigned long long)audio.captured);
}

static bool open_speaker(void) {
    UINT index;
    if (!windows_audio_resolve_device(false, audio.selected[0], &index)) return false;
    WAVEFORMATEX pcm = format(2);
    HWAVEOUT speaker;
    if (windows_winmm()->waveOutOpen(&speaker, index, &pcm, 0, 0, CALLBACK_NULL) || !prepare_speaker(speaker))
        return false;
    report_open(false, audio.selected[0], index);
    return true;
}

static bool open_microphone(void) {
    UINT index;
    if (!windows_audio_resolve_device(true, audio.selected[1], &index)) return false;
    WAVEFORMATEX pcm = format(1);
    HWAVEIN microphone;
    if (windows_winmm()->waveInOpen(&microphone, index, &pcm, 0, 0, CALLBACK_NULL) || !prepare_microphone(microphone))
        return false;
    report_open(true, audio.selected[1], index);
    return true;
}

static int open_error(MMRESULT error) {
    switch (error) {
    case MMSYSERR_BADDEVICEID:
    case MMSYSERR_NODRIVER: return -LINUX_ENODEV;
    case MMSYSERR_ALLOCATED: return -LINUX_EBUSY;
    case MMSYSERR_NOMEM: return -LINUX_ENOMEM;
    case WAVERR_BADFORMAT: return -LINUX_EINVAL;
    default: return -LINUX_EIO;
    }
}

static int select_speaker(UINT index, const char *id) {
    HWAVEOUT replacement = NULL;
    WAVEFORMATEX pcm = format(2);
    MMRESULT error = windows_winmm()->waveOutOpen(audio.speaker ? &replacement : NULL, index, &pcm, 0, 0,
                                 audio.speaker ? CALLBACK_NULL : WAVE_FORMAT_QUERY);
    if (error) return open_error(error);
    if (replacement) {
        retire_playback();
        if (!prepare_speaker(replacement)) {
            retire_playback();
            return -LINUX_EIO;
        }
        audio.last_play = GetTickCount64();
        report_open(false, id, index);
    }
    audio.output_retry = 0;
    return 0;
}

static int select_microphone(UINT index, const char *id) {
    HWAVEIN replacement = NULL;
    WAVEFORMATEX pcm = format(1);
    MMRESULT error = windows_winmm()->waveInOpen(audio.microphone ? &replacement : NULL, index, &pcm, 0, 0,
                                audio.microphone ? CALLBACK_NULL : WAVE_FORMAT_QUERY);
    if (error) return open_error(error);
    if (replacement) {
        retire_capture();
        if (!prepare_microphone(replacement)) {
            retire_capture();
            return -LINUX_EIO;
        }
        report_open(true, id, index);
    }
    audio.input_retry = 0;
    return 0;
}

static int select_device(bool input, const char *id) {
    UINT index;
    if (!windows_audio_resolve_device(input, id, &index)) return -LINUX_ENODEV;
    if (!strcmp(audio.selected[input], id)) return 0;
    // If a stream is open, try opening the new device before retiring the working one.
    // With no host handle, query format support without activating the hardware.
    int error = input ? select_microphone(index, id) : select_speaker(index, id);
    if (!error) strcpy(audio.selected[input], id);
    return error;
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
        if (windows_winmm()->waveOutWrite(audio.speaker, &buffer->header, sizeof(WAVEHDR)) != MMSYSERR_NOERROR) goto retry;
        buffer->pending = (DWORD)count;
        audio.last_play = now;
        audio.next_play = (audio.next_play + 1) % QUEUE;
    }
    return;

retry:
    retire_playback();
    audio.output_retry = now + 500;
}

static bool capture_requested(void) {
    KernelStat status;
    return !kernel_tmpfs_ops.stat(&audio.tmp, (KernelFsNode){0}, capture_marker, 1, &status) &&
           kernel_dirent_type(status.mode) == KERNEL_DT_REG;
}

static void pump_capture(ULONGLONG now) {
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
        if (windows_winmm()->waveInAddBuffer(audio.microphone, header, sizeof(*header)) != MMSYSERR_NOERROR) goto retry;
        audio.next_record = (audio.next_record + 1) % QUEUE;
    }
    return;

retry:
    retire_capture();
    close_fifo(&audio.input);
    audio.input_retry = now + 500;
}

// Keep the guest's PulseAudio streams clocked with no host endpoints. Limit catch-up
// to one queue of PCM when the host schedules the thread late.
static void pump_detached(ULONGLONG now, bool capture) {
    if (now < audio.detached_due) return;
    ULONGLONG periods = 1 + (now - audio.detached_due) / PERIOD_MS;
    audio.detached_due += periods * PERIOD_MS;
    if (periods > QUEUE) periods = QUEUE;

    char playback[STEREO_BYTES];
    open_fifo(&audio.output, output_path, KOPEN_RDONLY);
    for (unsigned i = 0; i < periods && audio.output.ops; ++i) {
        int64_t count = kernel_file_read(audio.output, playback, sizeof(playback), NULL);
        if (count <= 0) {
            if (count != -LINUX_EAGAIN) close_fifo(&audio.output);
            break;
        }
        audio.discarded += (uint64_t)count;
    }

    if (!capture) return;
    static const char silence[MONO_BYTES];
    open_fifo(&audio.input, input_path, KOPEN_WRONLY);
    for (unsigned i = 0; i < periods && audio.input.ops; ++i) {
        int64_t count = kernel_file_write(audio.input, silence, sizeof(silence), NULL);
        if (count <= 0) {
            if (count < 0 && count != -LINUX_EAGAIN) close_fifo(&audio.input);
            break;
        }
        audio.silence += (uint64_t)count;
    }
}

static void apply_route(AudioRoute requested, ULONGLONG now) {
    if (requested == AUDIO_DETACHED) {
        retire_playback();
        retire_capture();
        audio.detached_due = now;
    } else {
        audio.input_retry = audio.output_retry = 0;
    }
    if (audio.stats)
        fprintf(stderr, "vmia audio: route=%s played_bytes=%llu captured_bytes=%llu "
                        "discarded_bytes=%llu silence_bytes=%llu\n",
                requested == AUDIO_DETACHED ? "detached" : "attached",
                (unsigned long long)audio.played, (unsigned long long)audio.captured,
                (unsigned long long)audio.discarded, (unsigned long long)audio.silence);
}

static AudioRoute apply_request(AudioRoute active, ULONGLONG now) {
    AcquireSRWLockShared(&route_lock);
    bool running = audio.running, pending = audio.pending;
    AudioRequest request = audio.request;
    ReleaseSRWLockShared(&route_lock);
    if (!running) return AUDIO_STOPPED;
    if (!pending) return active;

    int error = 0;
    if (request.operation == SET_ROUTE) {
        if (active != request.route) apply_route(request.route, now);
        active = request.route;
    } else {
        error = select_device(request.operation == SELECT_INPUT, request.id);
    }

    AcquireSRWLockExclusive(&route_lock);
    audio.result = error;
    audio.pending = false;
    WakeAllConditionVariable(&route_changed);
    ReleaseSRWLockExclusive(&route_lock);
    return active;
}

static DWORD WINAPI audio_main(void *argument) {
    (void)argument;
    AudioRoute route = AUDIO_ATTACHED;
    while (WaitForSingleObject(audio.stop, 5) == WAIT_TIMEOUT) {
        ULONGLONG now = GetTickCount64();
        route = apply_request(route, now);
        if (route == AUDIO_STOPPED) break;
        bool capture = capture_requested();
        if (!capture) {
            retire_capture();
            close_fifo(&audio.input);
        }
        if (route == AUDIO_ATTACHED) {
            pump_playback(now);
            if (capture) pump_capture(now);
        } else {
            pump_detached(now, capture);
        }
    }
    retire_capture();
    retire_playback();
    close_fifo(&audio.input);
    close_fifo(&audio.output);
    return 0;
}

DWORD windows_audio_start(struct Instance *instance, int stats) {
    if (!windows_winmm()) return ERROR_MOD_NOT_FOUND;
    if (kernel_tmpfs_attach(&audio.tmp, instance, "/tmp")) return ERROR_INVALID_DATA;
    audio.stats = stats;
    strcpy(audio.selected[0], "default");
    strcpy(audio.selected[1], "default");
    audio.stop = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!audio.stop) {
        DWORD error = GetLastError();
        kernel_tmpfs_process_exit(&audio.tmp);
        return error;
    }
    AcquireSRWLockExclusive(&route_lock);
    audio.thread = CreateThread(NULL, 0, audio_main, NULL, 0, NULL);
    DWORD error = audio.thread ? ERROR_SUCCESS : GetLastError();
    if (audio.thread) audio.running = true;
    ReleaseSRWLockExclusive(&route_lock);
    if (audio.thread) return ERROR_SUCCESS;
    CloseHandle(audio.stop);
    kernel_tmpfs_process_exit(&audio.tmp);
    return error;
}

static int request_audio(const AudioRequest *request) {
    AcquireSRWLockExclusive(&requests);
    AcquireSRWLockExclusive(&route_lock);
    if (audio.running) {
        audio.request = *request;
        audio.pending = true;
        while (audio.running && audio.pending)
            SleepConditionVariableSRW(&route_changed, &route_lock, INFINITE, 0);
    }
    int error = audio.running ? audio.result : -LINUX_ENODEV;
    ReleaseSRWLockExclusive(&route_lock);
    ReleaseSRWLockExclusive(&requests);
    return error;
}

int windows_audio_set_attached(bool attached) {
    AudioRequest request = {.operation = SET_ROUTE, .route = attached ? AUDIO_ATTACHED : AUDIO_DETACHED};
    return request_audio(&request);
}

int windows_audio_select(bool input, const char *id) {
    AudioRequest request = {.operation = input ? SELECT_INPUT : SELECT_OUTPUT};
    size_t length = strlen(id);
    if (!length || length >= sizeof(request.id)) return -LINUX_EINVAL;
    memcpy(request.id, id, length + 1);
    return request_audio(&request);
}

void windows_audio_stop(void) {
    if (!audio.thread) return;
    AcquireSRWLockExclusive(&route_lock);
    audio.running = false;
    WakeAllConditionVariable(&route_changed);
    ReleaseSRWLockExclusive(&route_lock);
    SetEvent(audio.stop);
    WaitForSingleObject(audio.thread, INFINITE);
    CloseHandle(audio.thread);
    CloseHandle(audio.stop);
    if (audio.stats)
        fprintf(stderr, "vmia audio: played_bytes=%llu captured_bytes=%llu\n",
                (unsigned long long)audio.played, (unsigned long long)audio.captured);
    kernel_tmpfs_process_exit(&audio.tmp);
    audio.thread = NULL;
}
