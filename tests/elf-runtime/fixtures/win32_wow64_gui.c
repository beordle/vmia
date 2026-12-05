#define COBJMACROS
#define WIN32_LEAN_AND_MEAN
#include <stdio.h>
#include <windows.h>
#include <objbase.h>

int main(void)
{
    static const CLSID multi_language = {
        0x275c23e2, 0x3747, 0x11d0, {0x9f, 0xea, 0x00, 0xaa, 0x00, 0x3f, 0x86, 0x46}
    };
    HRESULT result = CoInitializeEx(NULL, COINIT_APARTMENTTHREADED);
    if (FAILED(result)) return 1;
    IUnknown *language;
    result = CoCreateInstance(&multi_language, NULL, CLSCTX_INPROC_SERVER, &IID_IUnknown, (void **)&language);
    if (SUCCEEDED(result)) IUnknown_Release(language);
    CoUninitialize();
    if (FAILED(result)) {
        fprintf(stderr, "32-bit Multi Language Support activation failed (HRESULT %08lx)\n", (unsigned long)result);
        return 2;
    }

    HWND window = CreateWindowExA(0, "STATIC", "VMIA Win32 window",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 300, 160,
        NULL, NULL, GetModuleHandleA(NULL), NULL);
    if (!window || !SetTimer(window, 1, 60000, NULL)) return 3;

    MSG message;
    int status;
    while ((status = GetMessageA(&message, NULL, 0, 0)) > 0 && message.message != WM_TIMER) {
        TranslateMessage(&message);
        DispatchMessageA(&message);
    }
    DestroyWindow(window);
    if (status <= 0) return 4;
    puts("win32 wow64 window ok");
    return 0;
}
