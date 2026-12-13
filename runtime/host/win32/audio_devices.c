#define COBJMACROS
#include "audio_devices.h"

#include <initguid.h>
#include <mmdeviceapi.h>
#include <functiondiscoverykeys_devpkey.h>
#include <mmsystem.h>
#include <mmddk.h>
#include <stdio.h>
#include <string.h>
#include <wchar.h>
#include "desktop_api.h"

static UINT device_count(bool input) {
    return input ? windows_winmm()->waveInGetNumDevs() : windows_winmm()->waveOutGetNumDevs();
}

static MMRESULT device_message(bool input, UINT index, UINT message, DWORD_PTR first, DWORD_PTR second) {
    return input ? windows_winmm()->waveInMessage((HWAVEIN)(UINT_PTR)index, message, first, second)
                 : windows_winmm()->waveOutMessage((HWAVEOUT)(UINT_PTR)index, message, first, second);
}

static bool endpoint_id(bool input, UINT index, wchar_t out[WINDOWS_AUDIO_DEVICE_ID]) {
    // Native WinMM writes a DWORD here. Wine writes a DWORD_PTR even for a wave device ID.
    DWORD_PTR size = 0;
    if (device_message(input, index, DRV_QUERYFUNCTIONINSTANCEIDSIZE, (DWORD_PTR)&size, 0) ||
        size < sizeof(wchar_t) || size % sizeof(wchar_t) ||
        size > WINDOWS_AUDIO_DEVICE_ID * sizeof(wchar_t)) return false;
    memset(out, 0, WINDOWS_AUDIO_DEVICE_ID * sizeof(wchar_t));
    return !device_message(input, index, DRV_QUERYFUNCTIONINSTANCEID, (DWORD_PTR)out, size) &&
           out[0] && !out[size / sizeof(wchar_t) - 1];
}

static void printable_id(UINT index, const wchar_t *endpoint, char out[WINDOWS_AUDIO_DEVICE_ID]) {
    if (endpoint && WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, endpoint, -1, out,
                                        WINDOWS_AUDIO_DEVICE_ID, NULL, NULL) &&
        !strchr(out, '\r') && !strchr(out, '\n') && !strchr(out, '\t')) return;
    snprintf(out, WINDOWS_AUDIO_DEVICE_ID, "winmm:%u", index);
}

bool windows_audio_resolve_device(bool input, const char *id, UINT *index) {
    if (!strcmp(id, "default")) {
        *index = WAVE_MAPPER;
        return true;
    }
    if (!windows_winmm()) return false;
    UINT count = device_count(input);
    for (UINT i = 0; i < count; ++i) {
        wchar_t endpoint[WINDOWS_AUDIO_DEVICE_ID];
        char candidate[WINDOWS_AUDIO_DEVICE_ID];
        printable_id(i, endpoint_id(input, i, endpoint) ? endpoint : NULL, candidate);
        if (!strcmp(id, candidate)) {
            *index = i;
            return true;
        }
    }
    return false;
}

static UINT preferred_wave_device(bool input) {
    DWORD index = WAVE_MAPPER, flags = 0;
    return device_message(input, WAVE_MAPPER, DRVM_MAPPER_PREFERRED_GET, (DWORD_PTR)&index, (DWORD_PTR)&flags)
               ? WAVE_MAPPER : (UINT)index;
}

static LPWSTR preferred_endpoint(IMMDeviceEnumerator *devices, bool input) {
    IMMDevice *device = NULL;
    if (!devices || FAILED(IMMDeviceEnumerator_GetDefaultAudioEndpoint(
                        devices, input ? eCapture : eRender, eMultimedia, &device))) return NULL;
    LPWSTR id = NULL;
    IMMDevice_GetId(device, &id);
    IMMDevice_Release(device);
    return id;
}

static void friendly_name(IMMDevice *device, char *name, int capacity) {
    IPropertyStore *properties = NULL;
    if (SUCCEEDED(IMMDevice_OpenPropertyStore(device, STGM_READ, &properties))) {
        PROPVARIANT value;
        PropVariantInit(&value);
        if (SUCCEEDED(IPropertyStore_GetValue(properties, &PKEY_Device_FriendlyName, &value)) &&
            value.vt == VT_LPWSTR && value.pwszVal) {
            int bytes = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.pwszVal, -1, NULL, 0, NULL, NULL);
            if (bytes > 0 && bytes <= capacity)
                WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.pwszVal, -1, name, capacity, NULL, NULL);
        }
        windows_ole32()->PropVariantClear(&value);
        IPropertyStore_Release(properties);
    }
}

static bool print_line(HANDLE console, const char *line) {
    if (!console) return fputs(line, stdout) >= 0;
    wchar_t text[WINDOWS_AUDIO_DEVICE_ID + 600];
    int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, line, -1, text,
                                     sizeof(text) / sizeof(*text));
    DWORD written;
    return length > 0 && WriteConsoleW(console, text, (DWORD)(length - 1), &written, NULL) &&
           written == (DWORD)(length - 1);
}

static bool print_device(HANDLE console, bool input, const char *id, bool preferred, char *name) {
    for (char *p = name; *p; ++p)
        if ((unsigned char)*p < ' ' || *p == '\x7f') *p = ' ';
    char line[WINDOWS_AUDIO_DEVICE_ID + 600];
    snprintf(line, sizeof(line), "%s\t%s\t%s\t%s%s", input ? "input" : "output", id,
             preferred ? "yes" : "-", name, console ? "\r\n" : "\n");
    return print_line(console, line);
}

static bool list_wave_devices(HANDLE console, bool input) {
    UINT count = device_count(input), preferred = preferred_wave_device(input);
    for (UINT i = 0; i < count; ++i) {
        WAVEINCAPSW capture = {0};
        WAVEOUTCAPSW playback = {0};
        if (input ? windows_winmm()->waveInGetDevCapsW(i, &capture, sizeof(capture)) :
                    windows_winmm()->waveOutGetDevCapsW(i, &playback, sizeof(playback))) continue;
        wchar_t *product = input ? capture.szPname : playback.szPname;
        product[MAXPNAMELEN - 1] = 0;
        wchar_t endpoint[WINDOWS_AUDIO_DEVICE_ID];
        char id[WINDOWS_AUDIO_DEVICE_ID], name[512] = "(unnamed)";
        printable_id(i, endpoint_id(input, i, endpoint) ? endpoint : NULL, id);
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, product, -1, name, sizeof(name), NULL, NULL))
            strcpy(name, "(unnamed)");
        if (!print_device(console, input, id, i == preferred, name)) return false;
    }
    return true;
}

static bool list_direction(IMMDeviceEnumerator *devices, HANDLE console, bool input) {
    IMMDeviceCollection *collection = NULL;
    if (!devices || FAILED(IMMDeviceEnumerator_EnumAudioEndpoints(
                        devices, input ? eCapture : eRender, DEVICE_STATE_ACTIVE, &collection)))
        return list_wave_devices(console, input);
    UINT count = 0;
    bool printed = SUCCEEDED(IMMDeviceCollection_GetCount(collection, &count));
    LPWSTR preferred = preferred_endpoint(devices, input);
    for (UINT i = 0; printed && i < count; ++i) {
        IMMDevice *device = NULL;
        if (FAILED(IMMDeviceCollection_Item(collection, i, &device))) continue;
        LPWSTR endpoint = NULL;
        if (SUCCEEDED(IMMDevice_GetId(device, &endpoint))) {
            char name[512] = "(unnamed)";
            char id[WINDOWS_AUDIO_DEVICE_ID];
            if (WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, endpoint, -1, id, sizeof(id), NULL, NULL)) {
                friendly_name(device, name, sizeof(name));
                printed = print_device(console, input, id, preferred && !wcscmp(preferred, endpoint), name);
            }
        }
        windows_ole32()->CoTaskMemFree(endpoint);
        IMMDevice_Release(device);
    }
    windows_ole32()->CoTaskMemFree(preferred);
    IMMDeviceCollection_Release(collection);
    return printed;
}

int windows_audio_list_devices(void) {
    if (!windows_winmm() || !windows_ole32()) return 1;
    HRESULT initialized = windows_ole32()->CoInitializeEx(NULL, COINIT_MULTITHREADED);
    IMMDeviceEnumerator *devices = NULL;
    if (SUCCEEDED(initialized))
        windows_ole32()->CoCreateInstance(&CLSID_MMDeviceEnumerator, NULL, CLSCTX_INPROC_SERVER, &IID_IMMDeviceEnumerator,
                         (void **)&devices);
    HANDLE console = GetStdHandle(STD_OUTPUT_HANDLE);
    DWORD mode;
    if (!GetConsoleMode(console, &mode)) console = NULL;
    bool printed = print_line(console, console ? "DIRECTION\tID\tDEFAULT\tNAME\r\n" :
                                                 "DIRECTION\tID\tDEFAULT\tNAME\n") &&
                   list_direction(devices, console, false) && list_direction(devices, console, true);
    if (devices) IMMDeviceEnumerator_Release(devices);
    if (SUCCEEDED(initialized)) windows_ole32()->CoUninitialize();
    return !printed || ferror(stdout) ? 1 : 0;
}
