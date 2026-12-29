// A Windows program that makes sound: a second of 440 Hz with waveOut, then one of 660 Hz with
// DirectSound, and says how long each took. For Wine over the instance's sound card
// (runtime/refactor/62-audio.md); tests/linux/audio_file.py reads what was played.
#include <windows.h>
#include <mmsystem.h>
#include <dsound.h>
#include <math.h>
#include <stdio.h>

enum { RATE = 44100 };
static short samples[RATE * 2];

static void tone(double hz) {
    for (int i = 0; i < RATE; ++i) samples[2 * i] = samples[2 * i + 1] = (short)(12000 * sin(6.283185307179586 * hz * i / RATE));
}

static int with_wave_out(const WAVEFORMATEX *format) {
    HANDLE done = CreateEventA(NULL, FALSE, FALSE, NULL);
    HWAVEOUT out;
    MMRESULT error = waveOutOpen(&out, WAVE_MAPPER, format, (DWORD_PTR)done, 0, CALLBACK_EVENT);
    if (error) return printf("waveOutOpen: %u\n", error), 1;
    WAVEHDR header = {.lpData = (LPSTR)samples, .dwBufferLength = sizeof(samples)};
    waveOutPrepareHeader(out, &header, sizeof(header));
    DWORD start = GetTickCount();
    if ((error = waveOutWrite(out, &header, sizeof(header)))) return printf("waveOutWrite: %u\n", error), 1;
    while (!(header.dwFlags & WHDR_DONE) && GetTickCount() - start < 10000) WaitForSingleObject(done, 100);
    printf("waveOut: %s after %lu ms\n", header.dwFlags & WHDR_DONE ? "done" : "NOT DONE", GetTickCount() - start);
    waveOutUnprepareHeader(out, &header, sizeof(header));
    waveOutClose(out);
    return !(header.dwFlags & WHDR_DONE);
}

static int with_direct_sound(WAVEFORMATEX *format) {
    IDirectSound8 *device;
    HRESULT error = DirectSoundCreate8(NULL, &device, NULL);
    if (error) return printf("DirectSoundCreate8: %08lx\n", error), 1;
    IDirectSound8_SetCooperativeLevel(device, GetDesktopWindow(), DSSCL_PRIORITY);
    DSBUFFERDESC what = {.dwSize = sizeof(what), .dwFlags = DSBCAPS_GLOBALFOCUS, .dwBufferBytes = sizeof(samples),
                         .lpwfxFormat = format};
    IDirectSoundBuffer *buffer;
    if ((error = IDirectSound8_CreateSoundBuffer(device, &what, &buffer, NULL))) return printf("CreateSoundBuffer: %08lx\n", error), 1;
    void *into;
    DWORD size, status = DSBSTATUS_PLAYING;
    if ((error = IDirectSoundBuffer_Lock(buffer, 0, sizeof(samples), &into, &size, NULL, NULL, 0))) return printf("Lock: %08lx\n", error), 1;
    memcpy(into, samples, size);
    IDirectSoundBuffer_Unlock(buffer, into, size, NULL, 0);
    DWORD start = GetTickCount();
    if ((error = IDirectSoundBuffer_Play(buffer, 0, 0, 0))) return printf("Play: %08lx\n", error), 1;
    while (GetTickCount() - start < 10000 && !IDirectSoundBuffer_GetStatus(buffer, &status) && (status & DSBSTATUS_PLAYING)) Sleep(20);
    printf("DirectSound: %s after %lu ms\n", status & DSBSTATUS_PLAYING ? "STILL PLAYING" : "done", GetTickCount() - start);
    Sleep(300); // what the mixer still holds
    IDirectSoundBuffer_Release(buffer);
    IDirectSound8_Release(device);
    return (status & DSBSTATUS_PLAYING) != 0;
}

int main(void) {
    WAVEFORMATEX format = {.wFormatTag = WAVE_FORMAT_PCM, .nChannels = 2, .nSamplesPerSec = RATE, .wBitsPerSample = 16,
                           .nBlockAlign = 4, .nAvgBytesPerSec = RATE * 4};
    printf("devices: %u\n", waveOutGetNumDevs());
    tone(440);
    int failed = with_wave_out(&format);
    tone(660);
    failed |= with_direct_sound(&format);
    fflush(stdout);
    return failed;
}
