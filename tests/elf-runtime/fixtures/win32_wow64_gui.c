#define WIN32_LEAN_AND_MEAN
#include <stdio.h>
#include <windows.h>

int main(void)
{
    HWND window = CreateWindowExA(0, "STATIC", "VMIA Win32 window",
        WS_OVERLAPPEDWINDOW | WS_VISIBLE, CW_USEDEFAULT, CW_USEDEFAULT, 300, 160,
        NULL, NULL, GetModuleHandleA(NULL), NULL);
    if (!window || !SetTimer(window, 1, 60000, NULL)) return 1;

    MSG message;
    int status;
    while ((status = GetMessageA(&message, NULL, 0, 0)) > 0 && message.message != WM_TIMER) {
        TranslateMessage(&message);
        DispatchMessageA(&message);
    }
    DestroyWindow(window);
    if (status <= 0) return 2;
    puts("win32 wow64 window ok");
    return 0;
}
