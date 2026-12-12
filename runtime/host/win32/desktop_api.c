#include "desktop_api.h"

#include <string.h>

#define BIND(name) do {                                                  \
    FARPROC address = GetProcAddress(module, #name);                       \
    if (!address) { FreeLibrary(module); return FALSE; }                  \
    memcpy(&api->name, &address, sizeof(address));                        \
} while (0)

static BOOL CALLBACK load_user32(PINIT_ONCE once, void *parameter, void **context) {
    (void)once;
    (void)context;
    WindowsUser32 *api = parameter;
    HMODULE module = LoadLibraryExW(L"user32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return FALSE;
    BIND(CharLowerBuffW);
    BIND(CreateWindowExA);
    BIND(CreateWindowExW);
    BIND(DefWindowProcW);
    BIND(DestroyWindow);
    BIND(DispatchMessageW);
    BIND(GetDC);
    BIND(GetMessageW);
    BIND(RegisterClassW);
    BIND(ReleaseDC);
    return TRUE;
}

const WindowsUser32 *windows_user32(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static WindowsUser32 api;
    return InitOnceExecuteOnce(&once, load_user32, &api, NULL) ? &api : NULL;
}

static BOOL CALLBACK load_winmm(PINIT_ONCE once, void *parameter, void **context) {
    (void)once;
    (void)context;
    WindowsWinMM *api = parameter;
    HMODULE module = LoadLibraryExW(L"winmm.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return FALSE;
    BIND(waveInAddBuffer);
    BIND(waveInClose);
    BIND(waveInGetDevCapsW);
    BIND(waveInGetNumDevs);
    BIND(waveInMessage);
    BIND(waveInOpen);
    BIND(waveInPrepareHeader);
    BIND(waveInReset);
    BIND(waveInStart);
    BIND(waveInUnprepareHeader);
    BIND(waveOutClose);
    BIND(waveOutGetDevCapsW);
    BIND(waveOutGetNumDevs);
    BIND(waveOutMessage);
    BIND(waveOutOpen);
    BIND(waveOutPrepareHeader);
    BIND(waveOutReset);
    BIND(waveOutUnprepareHeader);
    BIND(waveOutWrite);
    return TRUE;
}

const WindowsWinMM *windows_winmm(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static WindowsWinMM api;
    return InitOnceExecuteOnce(&once, load_winmm, &api, NULL) ? &api : NULL;
}

static BOOL CALLBACK load_ole32(PINIT_ONCE once, void *parameter, void **context) {
    (void)once;
    (void)context;
    WindowsOle32 *api = parameter;
    HMODULE module = LoadLibraryExW(L"ole32.dll", NULL, LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (!module) return FALSE;
    BIND(CoCreateInstance);
    BIND(CoInitializeEx);
    BIND(CoTaskMemFree);
    BIND(CoUninitialize);
    BIND(PropVariantClear);
    return TRUE;
}

const WindowsOle32 *windows_ole32(void) {
    static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
    static WindowsOle32 api;
    return InitOnceExecuteOnce(&once, load_ole32, &api, NULL) ? &api : NULL;
}
