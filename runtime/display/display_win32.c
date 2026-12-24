#include "display_win32.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { WIN32_MAX_WINDOWS = 32 };

// Windows 8's pointer input (winuser.h's, named here: older headers have none), which a touchscreen's
// fingers come as; the mouse's comes as WM_MOUSEMOVE and the buttons' messages.
enum {
    VMIA_WM_POINTERUPDATE = 0x0245,
    VMIA_WM_POINTERDOWN = 0x0246,
    VMIA_WM_POINTERUP = 0x0247,
    VMIA_PT_TOUCH = 2,
    VMIA_POINTER_MESSAGE_FLAG_CANCELED = 0x8000, // in HIWORD(wParam)
};

typedef struct {
    int used;
    uint32_t id;
    HWND hwnd;
    int32_t width, height;
    unsigned char *pixels;
    size_t pixels_cap;
    int32_t frame_w, frame_h;
} Win32Win;

struct Win32Display {
    HMODULE user32, gdi32;
    CRITICAL_SECTION lock;
    HostDisplayCallbacks cb;
    Win32Win wins[WIN32_MAX_WINDOWS];
    int class_registered;

    ATOM (WINAPI *RegisterClassExW)(const WNDCLASSEXW *);
    HWND (WINAPI *CreateWindowExW)(DWORD, LPCWSTR, LPCWSTR, DWORD, int, int, int, int, HWND, HMENU, HINSTANCE, LPVOID);
    BOOL (WINAPI *DestroyWindow)(HWND);
    BOOL (WINAPI *ShowWindow)(HWND, int);
    BOOL (WINAPI *SetWindowTextW)(HWND, LPCWSTR);
    BOOL (WINAPI *SetWindowPos)(HWND, HWND, int, int, int, int, UINT);
    BOOL (WINAPI *AdjustWindowRect)(LPRECT, DWORD, BOOL);
    BOOL (WINAPI *InvalidateRect)(HWND, const RECT *, BOOL);
    BOOL (WINAPI *PeekMessageW)(LPMSG, HWND, UINT, UINT, UINT);
    BOOL (WINAPI *TranslateMessage)(const MSG *);
    LRESULT (WINAPI *DispatchMessageW)(const MSG *);
    LRESULT (WINAPI *DefWindowProcW)(HWND, UINT, WPARAM, LPARAM);
    HDC (WINAPI *BeginPaint)(HWND, LPPAINTSTRUCT);
    BOOL (WINAPI *EndPaint)(HWND, const PAINTSTRUCT *);
    HDC (WINAPI *GetDC)(HWND);
    int (WINAPI *ReleaseDC)(HWND, HDC);
    int (WINAPI *GetSystemMetrics)(int);
    LONG_PTR (WINAPI *SetWindowLongPtrW)(HWND, int, LONG_PTR);
    LONG_PTR (WINAPI *GetWindowLongPtrW)(HWND, int);
    // Optional: Windows 8's pointer input, and the mouse's capture.
    BOOL (WINAPI *GetPointerType)(UINT32, DWORD *);
    BOOL (WINAPI *ScreenToClient)(HWND, LPPOINT);
    HWND (WINAPI *SetCapture)(HWND);
    BOOL (WINAPI *ReleaseCapture)(void);
    int (WINAPI *StretchDIBits)(HDC, int, int, int, int, int, int, int, int, const void *,
                                const BITMAPINFO *, UINT, DWORD);
};

static Win32Display *g_win32_display;

static Win32Win *find_by_id(Win32Display *d, uint32_t id) {
    for (int i = 0; i < WIN32_MAX_WINDOWS; ++i)
        if (d->wins[i].used && d->wins[i].id == id) return &d->wins[i];
    return NULL;
}

static Win32Win *find_by_hwnd(Win32Display *d, HWND hwnd) {
    for (int i = 0; i < WIN32_MAX_WINDOWS; ++i)
        if (d->wins[i].used && d->wins[i].hwnd == hwnd) return &d->wins[i];
    return NULL;
}

static void blit_window(Win32Display *d, Win32Win *w, HDC hdc) {
    if (!w->pixels || w->frame_w <= 0 || w->frame_h <= 0) return;
    BITMAPINFO bmi;
    memset(&bmi, 0, sizeof(bmi));
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w->frame_w;
    bmi.bmiHeader.biHeight = -w->frame_h; // top-down BGRA matches Wayland ARGB8888
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    d->StretchDIBits(hdc, 0, 0, w->frame_w, w->frame_h, 0, 0, w->frame_w, w->frame_h,
                     w->pixels, &bmi, DIB_RGB_COLORS, SRCCOPY);
}

static LRESULT CALLBACK vmia_wndproc(HWND hwnd, UINT msg, WPARAM wp, LPARAM lp) {
    Win32Display *d = g_win32_display;
    if (!d) return 0;
    uint32_t win_id = 0;
    EnterCriticalSection(&d->lock);
    Win32Win *w = find_by_hwnd(d, hwnd);
    if (w) win_id = w->id;
    if (msg == WM_PAINT && w) {
        PAINTSTRUCT ps;
        HDC hdc = d->BeginPaint(hwnd, &ps);
        if (hdc) {
            blit_window(d, w, hdc);
            d->EndPaint(hwnd, &ps);
        }
        LeaveCriticalSection(&d->lock);
        return 0;
    }
    LeaveCriticalSection(&d->lock);

    if (win_id) {
        uint32_t ts = (uint32_t)GetTickCount();
        switch (msg) {
        case WM_MOUSEMOVE:
            if (d->cb.on_pointer_motion)
                d->cb.on_pointer_motion(d->cb.ctx, win_id, (double)(short)LOWORD(lp), (double)(short)HIWORD(lp), ts);
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONUP:
        case WM_RBUTTONDOWN:
        case WM_RBUTTONUP: {
            int pressed = msg == WM_LBUTTONDOWN || msg == WM_RBUTTONDOWN;
            // Where it was pressed (no WM_MOUSEMOVE need come before), and the window keeps the
            // mouse until it is let go, outside it too.
            if (pressed && d->cb.on_pointer_motion)
                d->cb.on_pointer_motion(d->cb.ctx, win_id, (double)(short)LOWORD(lp), (double)(short)HIWORD(lp), ts);
            if (pressed && d->SetCapture) d->SetCapture(hwnd);
            if (!pressed && d->ReleaseCapture) d->ReleaseCapture();
            if (d->cb.on_pointer_button)
                d->cb.on_pointer_button(d->cb.ctx, win_id,
                                        msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP ? DISPLAY_BTN_LEFT : DISPLAY_BTN_RIGHT,
                                        pressed, ts);
            return 0;
        }
        case VMIA_WM_POINTERDOWN:
        case VMIA_WM_POINTERUPDATE:
        case VMIA_WM_POINTERUP: {
            // A finger of a touchscreen: its own id from down to up. Taken here, DefWindowProc
            // makes no mouse messages of it; a pen's or the mouse's pointer it does make them of.
            UINT32 pointer = LOWORD(wp);
            DWORD type = 0;
            if (!d->cb.on_touch || !d->GetPointerType || !d->ScreenToClient || !d->GetPointerType(pointer, &type) ||
                type != VMIA_PT_TOUCH)
                break;
            POINT at = {(short)LOWORD(lp), (short)HIWORD(lp)}; // the screen's coordinates
            d->ScreenToClient(hwnd, &at);
            uint32_t phase = msg == VMIA_WM_POINTERDOWN ? DISPLAY_TOUCH_DOWN
                             : msg == VMIA_WM_POINTERUPDATE ? DISPLAY_TOUCH_MOTION
                             : (HIWORD(wp) & VMIA_POINTER_MESSAGE_FLAG_CANCELED) ? DISPLAY_TOUCH_CANCEL
                                                                                 : DISPLAY_TOUCH_UP;
            d->cb.on_touch(d->cb.ctx, win_id, pointer, phase, (double)at.x, (double)at.y, ts);
            return 0;
        }
        case WM_KEYDOWN:
        case WM_KEYUP:
            if (d->cb.on_key) {
                uint32_t scancode = (uint32_t)((lp >> 16) & 0x7fu);
                d->cb.on_key(d->cb.ctx, win_id, scancode, msg == WM_KEYDOWN, 0, 0, 0, ts);
            }
            return 0;
        case WM_SETFOCUS:
        case WM_KILLFOCUS:
            if (d->cb.on_focus) d->cb.on_focus(d->cb.ctx, win_id, msg == WM_SETFOCUS);
            return 0;
        case WM_SIZE:
            if (d->cb.on_configure)
                d->cb.on_configure(d->cb.ctx, win_id, (int32_t)LOWORD(lp), (int32_t)HIWORD(lp),
                                   wp == SIZE_MAXIMIZED, 0);
            return 0;
        case WM_CLOSE:
            if (d->cb.on_close) d->cb.on_close(d->cb.ctx, win_id);
            return 0;
        default:
            break;
        }
    }
    return d->DefWindowProcW(hwnd, msg, wp, lp);
}

static int w32_win_create(void *ctx, uint32_t win_id, int32_t width, int32_t height,
                          const char *title, int borderless, HostPopupPlacement popup, HostWindowPolicy policy) {
    Win32Display *d = ctx;
    (void)popup;
    (void)policy;
    if (width <= 0) width = 640;
    if (height <= 0) height = 480;
    DWORD style = borderless ? WS_POPUP : WS_OVERLAPPEDWINDOW;
    RECT r = {0, 0, width, height};
    d->AdjustWindowRect(&r, style, FALSE);

    WCHAR wtitle[128] = L"vmia";
    if (title && *title) MultiByteToWideChar(CP_UTF8, 0, title, -1, wtitle, 128);

    EnterCriticalSection(&d->lock);
    Win32Win *slot = NULL;
    for (int i = 0; i < WIN32_MAX_WINDOWS; ++i) {
        if (!d->wins[i].used) {
            slot = &d->wins[i];
            break;
        }
    }
    if (!slot) {
        LeaveCriticalSection(&d->lock);
        return -1;
    }
    HWND hwnd = d->CreateWindowExW(0, L"VmiaWaylandWin", wtitle, style, CW_USEDEFAULT, CW_USEDEFAULT,
                                   r.right - r.left, r.bottom - r.top, NULL, NULL, GetModuleHandleW(NULL), NULL);
    if (!hwnd) {
        LeaveCriticalSection(&d->lock);
        return -1;
    }
    *slot = (Win32Win){.used = 1, .id = win_id, .hwnd = hwnd, .width = width, .height = height};
    d->ShowWindow(hwnd, SW_SHOW);
    LeaveCriticalSection(&d->lock);
    return 0;
}

static void w32_win_destroy(void *ctx, uint32_t win_id) {
    Win32Display *d = ctx;
    EnterCriticalSection(&d->lock);
    Win32Win *w = find_by_id(d, win_id);
    if (w) {
        if (w->hwnd) d->DestroyWindow(w->hwnd);
        free(w->pixels);
        memset(w, 0, sizeof(*w));
    }
    LeaveCriticalSection(&d->lock);
}

static void w32_win_set_title(void *ctx, uint32_t win_id, const char *title) {
    Win32Display *d = ctx;
    if (!title) return;
    WCHAR wtitle[128];
    MultiByteToWideChar(CP_UTF8, 0, title, -1, wtitle, 128);
    EnterCriticalSection(&d->lock);
    Win32Win *w = find_by_id(d, win_id);
    if (w && w->hwnd) d->SetWindowTextW(w->hwnd, wtitle);
    LeaveCriticalSection(&d->lock);
}

static void w32_win_set_content_size(void *ctx, uint32_t win_id, int32_t width, int32_t height) {
    Win32Display *d = ctx;
    if (width <= 0 || height <= 0) return;
    EnterCriticalSection(&d->lock);
    Win32Win *w = find_by_id(d, win_id);
    if (w && w->hwnd && (w->width != width || w->height != height)) {
        w->width = width;
        w->height = height;
        RECT r = {0, 0, width, height};
        d->AdjustWindowRect(&r, WS_OVERLAPPEDWINDOW, FALSE);
        d->SetWindowPos(w->hwnd, NULL, 0, 0, r.right - r.left, r.bottom - r.top, SWP_NOMOVE | SWP_NOZORDER);
    }
    LeaveCriticalSection(&d->lock);
}

static void w32_win_present_argb(void *ctx, uint32_t win_id, const void *pixels,
                                 int32_t width, int32_t height, int32_t stride,
                                 int32_t scale, int has_alpha) {
    Win32Display *d = ctx;
    (void)scale;
    (void)has_alpha;
    if (!pixels || width <= 0 || height <= 0 || stride < width * 4) return;
    EnterCriticalSection(&d->lock);
    Win32Win *w = find_by_id(d, win_id);
    if (w && w->hwnd) {
        size_t need = (size_t)width * (size_t)height * 4u;
        if (need > w->pixels_cap) {
            unsigned char *p = realloc(w->pixels, need);
            if (!p) {
                LeaveCriticalSection(&d->lock);
                return;
            }
            w->pixels = p;
            w->pixels_cap = need;
        }
        for (int32_t y = 0; y < height; ++y) {
            memcpy(w->pixels + (size_t)y * (size_t)width * 4u,
                   (const unsigned char *)pixels + (size_t)y * (size_t)stride,
                   (size_t)width * 4u);
        }
        w->frame_w = width;
        w->frame_h = height;
        HDC hdc = d->GetDC(w->hwnd);
        if (hdc) {
            blit_window(d, w, hdc);
            d->ReleaseDC(w->hwnd, hdc);
        }
    }
    LeaveCriticalSection(&d->lock);
}

static void w32_noop_policy(void *c, uint32_t id, HostWindowPolicy p) { (void)c; (void)id; (void)p; }
static void w32_noop_pos(void *c, uint32_t id, int32_t x, int32_t y) { (void)c; (void)id; (void)x; (void)y; }
static void w32_noop_u32(void *c, uint32_t id) { (void)c; (void)id; }
static void w32_noop_u32_u32(void *c, uint32_t id, uint32_t v) { (void)c; (void)id; (void)v; }
static void w32_noop_u32_int(void *c, uint32_t id, int v) { (void)c; (void)id; (void)v; }
static void w32_noop_ime(void *c, uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)c; (void)id; (void)x; (void)y; (void)w; (void)h;
}
static int32_t w32_get_scale(void *ctx) { (void)ctx; return 1; }
static void w32_get_screen_size(void *ctx, int32_t *w, int32_t *h) {
    Win32Display *d = ctx;
    *w = d->GetSystemMetrics ? d->GetSystemMetrics(SM_CXSCREEN) : 1280;
    *h = d->GetSystemMetrics ? d->GetSystemMetrics(SM_CYSCREEN) : 800;
}
static void w32_clip_set(void *c, const char *u, size_t n) { (void)c; (void)u; (void)n; }
static char *w32_clip_get(void *c, size_t *n) { (void)c; *n = 0; return NULL; }

void win32_display_poll(Win32Display *d) {
    if (!d) return;
    MSG msg;
    while (d->PeekMessageW(&msg, NULL, 0, 0, PM_REMOVE)) {
        d->TranslateMessage(&msg);
        d->DispatchMessageW(&msg);
    }
}

#define LOAD_W32(mod, field, name)                                     \
    do {                                                               \
        *(void **)&d->field = (void *)GetProcAddress(d->mod, name);    \
        if (!d->field) {                                               \
            snprintf(why, why_size, "Win32 missing %s", name);         \
            win32_display_destroy(d);                                  \
            return NULL;                                               \
        }                                                              \
    } while (0)

Win32Display *win32_display_create(char *why, size_t why_size) {
    Win32Display *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    InitializeCriticalSection(&d->lock);
    d->user32 = LoadLibraryA("user32.dll");
    d->gdi32 = LoadLibraryA("gdi32.dll");
    if (!d->user32 || !d->gdi32) {
        snprintf(why, why_size, "cannot load user32.dll / gdi32.dll");
        win32_display_destroy(d);
        return NULL;
    }
    LOAD_W32(user32, RegisterClassExW, "RegisterClassExW");
    LOAD_W32(user32, CreateWindowExW, "CreateWindowExW");
    LOAD_W32(user32, DestroyWindow, "DestroyWindow");
    LOAD_W32(user32, ShowWindow, "ShowWindow");
    LOAD_W32(user32, SetWindowTextW, "SetWindowTextW");
    LOAD_W32(user32, SetWindowPos, "SetWindowPos");
    LOAD_W32(user32, AdjustWindowRect, "AdjustWindowRect");
    LOAD_W32(user32, InvalidateRect, "InvalidateRect");
    LOAD_W32(user32, PeekMessageW, "PeekMessageW");
    LOAD_W32(user32, TranslateMessage, "TranslateMessage");
    LOAD_W32(user32, DispatchMessageW, "DispatchMessageW");
    LOAD_W32(user32, DefWindowProcW, "DefWindowProcW");
    LOAD_W32(user32, BeginPaint, "BeginPaint");
    LOAD_W32(user32, EndPaint, "EndPaint");
    LOAD_W32(user32, GetDC, "GetDC");
    LOAD_W32(user32, ReleaseDC, "ReleaseDC");
    LOAD_W32(user32, GetSystemMetrics, "GetSystemMetrics");
    LOAD_W32(gdi32, StretchDIBits, "StretchDIBits");
    *(void **)&d->GetPointerType = (void *)GetProcAddress(d->user32, "GetPointerType"); // Windows 8
    *(void **)&d->ScreenToClient = (void *)GetProcAddress(d->user32, "ScreenToClient");
    *(void **)&d->SetCapture = (void *)GetProcAddress(d->user32, "SetCapture");
    *(void **)&d->ReleaseCapture = (void *)GetProcAddress(d->user32, "ReleaseCapture");

    g_win32_display = d;
    WNDCLASSEXW wc;
    memset(&wc, 0, sizeof(wc));
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = vmia_wndproc;
    wc.hInstance = GetModuleHandleW(NULL);
    wc.lpszClassName = L"VmiaWaylandWin";
    d->RegisterClassExW(&wc);
    d->class_registered = 1;
    return d;
}

void win32_display_set_callbacks(Win32Display *d, const HostDisplayCallbacks *cb) {
    if (d && cb) d->cb = *cb;
}

static void w32_win_minimize(void *ctx, uint32_t id) {
    Win32Display *d = ctx;
    if (!d || !d->ShowWindow) return;
    EnterCriticalSection(&d->lock);
    Win32Win *w = find_by_id(d, id);
    HWND hwnd = w ? w->hwnd : NULL;
    LeaveCriticalSection(&d->lock);
    if (hwnd) d->ShowWindow(hwnd, SW_MINIMIZE);
}

HostDisplayHal win32_display_hal(Win32Display *d) {
    return (HostDisplayHal){
        .ctx = d,
        .win_create = w32_win_create,
        .win_destroy = w32_win_destroy,
        .win_set_title = w32_win_set_title,
        .win_set_policy = w32_noop_policy,
        .win_set_content_size = w32_win_set_content_size,
        .win_set_position = w32_noop_pos,
        .win_begin_move = w32_noop_u32,
        .win_begin_resize = w32_noop_u32_u32,
        .win_minimize = w32_win_minimize,
        .win_set_maximized = w32_noop_u32_int,
        .win_set_fullscreen = w32_noop_u32_int,
        .win_set_ime_cursor_rect = w32_noop_ime,
        .win_present_argb = w32_win_present_argb,
        .get_scale = w32_get_scale,
        .get_screen_size = w32_get_screen_size,
        .clipboard_set_text = w32_clip_set,
        .clipboard_get_text = w32_clip_get,
    };
}

void win32_display_destroy(Win32Display *d) {
    if (!d) return;
    for (int i = 0; i < WIN32_MAX_WINDOWS; ++i) {
        if (d->wins[i].used) {
            if (d->wins[i].hwnd && d->DestroyWindow) d->DestroyWindow(d->wins[i].hwnd);
            free(d->wins[i].pixels);
        }
    }
    if (g_win32_display == d) g_win32_display = NULL;
    if (d->gdi32) FreeLibrary(d->gdi32);
    if (d->user32) FreeLibrary(d->user32);
    DeleteCriticalSection(&d->lock);
    free(d);
}
