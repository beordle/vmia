#ifndef VMIA_WIN32_DESKTOP_API_H
#define VMIA_WIN32_DESKTOP_API_H

// The launcher, its broker and the sandboxed worker share one executable.
// Importing desktop libraries at process startup would require a usable
// desktop even in a headless AppContainer. Each getter loads a system DLL on
// first use, returns NULL on failure and keeps successful bindings for life.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>
#include <objbase.h>
#include <propidl.h>

typedef struct {
    __typeof__(&CharLowerBuffW) CharLowerBuffW;
    __typeof__(&CreateWindowExA) CreateWindowExA;
    __typeof__(&CreateWindowExW) CreateWindowExW;
    __typeof__(&DefWindowProcW) DefWindowProcW;
    __typeof__(&DestroyWindow) DestroyWindow;
    __typeof__(&DispatchMessageW) DispatchMessageW;
    __typeof__(&GetDC) GetDC;
    __typeof__(&GetMessageW) GetMessageW;
    __typeof__(&RegisterClassW) RegisterClassW;
    __typeof__(&ReleaseDC) ReleaseDC;
} WindowsUser32;

const WindowsUser32 *windows_user32(void);

typedef struct {
    __typeof__(&waveInAddBuffer) waveInAddBuffer;
    __typeof__(&waveInClose) waveInClose;
    __typeof__(&waveInGetDevCapsW) waveInGetDevCapsW;
    __typeof__(&waveInGetNumDevs) waveInGetNumDevs;
    __typeof__(&waveInMessage) waveInMessage;
    __typeof__(&waveInOpen) waveInOpen;
    __typeof__(&waveInPrepareHeader) waveInPrepareHeader;
    __typeof__(&waveInReset) waveInReset;
    __typeof__(&waveInStart) waveInStart;
    __typeof__(&waveInUnprepareHeader) waveInUnprepareHeader;
    __typeof__(&waveOutClose) waveOutClose;
    __typeof__(&waveOutGetDevCapsW) waveOutGetDevCapsW;
    __typeof__(&waveOutGetNumDevs) waveOutGetNumDevs;
    __typeof__(&waveOutMessage) waveOutMessage;
    __typeof__(&waveOutOpen) waveOutOpen;
    __typeof__(&waveOutPrepareHeader) waveOutPrepareHeader;
    __typeof__(&waveOutReset) waveOutReset;
    __typeof__(&waveOutUnprepareHeader) waveOutUnprepareHeader;
    __typeof__(&waveOutWrite) waveOutWrite;
} WindowsWinMM;

const WindowsWinMM *windows_winmm(void);

typedef struct {
    __typeof__(&CoCreateInstance) CoCreateInstance;
    __typeof__(&CoInitializeEx) CoInitializeEx;
    __typeof__(&CoTaskMemFree) CoTaskMemFree;
    __typeof__(&CoUninitialize) CoUninitialize;
    __typeof__(&PropVariantClear) PropVariantClear;
} WindowsOle32;

const WindowsOle32 *windows_ole32(void);

#endif
