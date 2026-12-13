// Windows WGL OpenGL 3.3 Core Profile backend for HostGlesApi (zero external dependencies;
// dynamically loads opengl32.dll and gdi32.dll/user32.dll via LoadLibraryA).
#include "host/win32/gles_wgl.h"
#include "host/gles/gles_loader.h"
#include "host/vulkan/host_vk_native.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "desktop_api.h"

typedef HGLRC (WINAPI *WglCreateContextFn)(HDC);
typedef BOOL (WINAPI *WglDeleteContextFn)(HGLRC);
typedef BOOL (WINAPI *WglMakeCurrentFn)(HDC, HGLRC);
typedef PROC (WINAPI *WglGetProcAddressFn)(LPCSTR);
typedef HGLRC (WINAPI *WglCreateContextAttribsARBFn)(HDC, HGLRC, const int *);

enum {
    WGL_CONTEXT_MAJOR_VERSION_ARB_VAL = 0x2091,
    WGL_CONTEXT_MINOR_VERSION_ARB_VAL = 0x2092,
    WGL_CONTEXT_PROFILE_MASK_ARB_VAL = 0x9126,
    WGL_CONTEXT_CORE_PROFILE_BIT_ARB_VAL = 0x0001,
};

typedef int (WINAPI *ChoosePixelFormatFn)(HDC, const PIXELFORMATDESCRIPTOR *);
typedef BOOL (WINAPI *SetPixelFormatFn)(HDC, int, const PIXELFORMATDESCRIPTOR *);

struct Win32Gles {
    HMODULE gl_lib;
    HMODULE gdi_lib;
    HWND hwnd;
    HDC hdc;
    ChoosePixelFormatFn choose_pf;
    SetPixelFormatFn set_pf;
    WglCreateContextFn wgl_create;
    WglDeleteContextFn wgl_delete;
    WglMakeCurrentFn wgl_make_current;
    WglGetProcAddressFn wgl_get_proc;
    WglCreateContextAttribsARBFn wgl_create_attribs;
    GlesNativeLoader *loader;
    HostGles *host_gles;
    HostVkNative *host_vk;
};

static uintptr_t wgl_ctx_create(void *ctx, int major, int minor, int shared) {
    (void)major; (void)minor; (void)shared;
    Win32Gles *w = ctx;
    if (w->wgl_create_attribs) {
        int attrs[] = {
            WGL_CONTEXT_MAJOR_VERSION_ARB_VAL, 3,
            WGL_CONTEXT_MINOR_VERSION_ARB_VAL, 3,
            WGL_CONTEXT_PROFILE_MASK_ARB_VAL, WGL_CONTEXT_CORE_PROFILE_BIT_ARB_VAL,
            0,
        };
        HGLRC rc = w->wgl_create_attribs(w->hdc, NULL, attrs);
        if (rc) return (uintptr_t)rc;
    }
    return (uintptr_t)w->wgl_create(w->hdc);
}

static void wgl_ctx_destroy(void *ctx, uintptr_t handle) {
    Win32Gles *w = ctx;
    if (handle) w->wgl_delete((HGLRC)handle);
}

static int wgl_ctx_make_current(void *ctx, uintptr_t handle) {
    Win32Gles *w = ctx;
    return w->wgl_make_current(handle ? w->hdc : NULL, (HGLRC)handle) ? 0 : -1;
}

static void *wgl_resolve(void *ctx, const char *name) {
    Win32Gles *w = ctx;
    void *p = NULL;
    if (w->wgl_get_proc) {
        PROC fn = w->wgl_get_proc(name);
        memcpy(&p, &fn, sizeof(p));
        // WGL returns 0, 1, 2, 3, or -1 on failure for core 1.1 functions.
        uintptr_t u = (uintptr_t)p;
        if (u <= 3u || u == ~(uintptr_t)0) p = NULL;
    }
    if (!p && w->gl_lib) {
        FARPROC fn = GetProcAddress(w->gl_lib, name);
        memcpy(&p, &fn, sizeof(p));
    }
    return p;
}

Win32Gles *win32_gles_start(char *why, size_t why_cap) {
    if (!windows_user32()) {
        if (why && why_cap) snprintf(why, why_cap, "Windows desktop not available for WGL");
        return NULL;
    }
    HMODULE gl = LoadLibraryA("opengl32.dll");
    if (!gl) {
        if (why && why_cap) snprintf(why, why_cap, "opengl32.dll not available");
        return NULL;
    }
    Win32Gles *w = calloc(1, sizeof(*w));
    if (!w) { FreeLibrary(gl); return NULL; }
    w->gl_lib = gl;
#define SYM(field, name) do { FARPROC _p = GetProcAddress(gl, name); memcpy(&w->field, &_p, sizeof(_p)); } while (0)
    SYM(wgl_create, "wglCreateContext");
    SYM(wgl_delete, "wglDeleteContext");
    SYM(wgl_make_current, "wglMakeCurrent");
    SYM(wgl_get_proc, "wglGetProcAddress");
#undef SYM
    if (!w->wgl_create || !w->wgl_delete || !w->wgl_make_current) {
        if (why && why_cap) snprintf(why, why_cap, "opengl32.dll missing WGL symbols");
        win32_gles_stop(w);
        return NULL;
    }

    w->hwnd = windows_user32()->CreateWindowExA(0, "STATIC", "vmia-gles", 0, 0, 0, 1, 1, NULL, NULL, NULL, NULL);
    w->hdc = w->hwnd ? windows_user32()->GetDC(w->hwnd) : NULL;
    if (!w->hdc) {
        if (why && why_cap) snprintf(why, why_cap, "failed to create hidden WGL device context");
        win32_gles_stop(w);
        return NULL;
    }
    PIXELFORMATDESCRIPTOR pfd;
    memset(&pfd, 0, sizeof(pfd));
    pfd.nSize = sizeof(pfd);
    pfd.nVersion = 1;
    pfd.dwFlags = PFD_DRAW_TO_WINDOW | PFD_SUPPORT_OPENGL | PFD_DOUBLEBUFFER;
    pfd.iPixelType = PFD_TYPE_RGBA;
    pfd.cColorBits = 32;
    pfd.cDepthBits = 24;
    pfd.cStencilBits = 8;
    HMODULE gdi = LoadLibraryA("gdi32.dll");
    if (!gdi) {
        if (why && why_cap) snprintf(why, why_cap, "gdi32.dll not available");
        win32_gles_stop(w);
        return NULL;
    }
    w->gdi_lib = gdi;
    {
        FARPROC _p;
        _p = GetProcAddress(gdi, "ChoosePixelFormat"); memcpy(&w->choose_pf, &_p, sizeof(_p));
        _p = GetProcAddress(gdi, "SetPixelFormat"); memcpy(&w->set_pf, &_p, sizeof(_p));
    }
    if (!w->choose_pf || !w->set_pf) {
        if (why && why_cap) snprintf(why, why_cap, "gdi32.dll missing pixel format symbols");
        win32_gles_stop(w);
        return NULL;
    }
    int pf = w->choose_pf(w->hdc, &pfd);
    if (!pf || !w->set_pf(w->hdc, pf, &pfd)) {
        if (why && why_cap) snprintf(why, why_cap, "SetPixelFormat failed");
        win32_gles_stop(w);
        return NULL;
    }

    // Bootstrap temporary context to query wglCreateContextAttribsARB for Core 3.3.
    HGLRC tmp = w->wgl_create(w->hdc);
    if (tmp && w->wgl_make_current(w->hdc, tmp)) {
        if (w->wgl_get_proc) {
            PROC fn = w->wgl_get_proc("wglCreateContextAttribsARB");
            memcpy(&w->wgl_create_attribs, &fn, sizeof(fn));
        }
        w->wgl_make_current(NULL, NULL);
    }
    if (tmp) w->wgl_delete(tmp);

    GlesNativeBackend backend = {
        .backend_ctx = w,
        .backend_name = "Windows WGL",
        .glsl_desktop_version = 330,
        .context_create = wgl_ctx_create,
        .context_destroy = wgl_ctx_destroy,
        .make_current = wgl_ctx_make_current,
        .get_proc = wgl_resolve,
        .get_proc_ctx = w,
    };
    HostGlesApi api;
    w->loader = gles_native_loader_new(&backend, &api);
    if (!w->loader) { win32_gles_stop(w); return NULL; }
    w->host_gles = host_gles_new(&api, NULL);
    if (!w->host_gles) { win32_gles_stop(w); return NULL; }
    w->host_vk = host_vk_native_new(host_gles_gpu(w->host_gles));
    return w;
}

void win32_gles_stop(Win32Gles *w) {
    if (!w) return;
    if (w->host_vk) host_vk_native_free(w->host_vk);
    if (w->host_gles) host_gles_free(w->host_gles);
    if (w->loader) gles_native_loader_free(w->loader);
    if (w->hwnd && w->hdc) windows_user32()->ReleaseDC(w->hwnd, w->hdc);
    if (w->hwnd) windows_user32()->DestroyWindow(w->hwnd);
    if (w->gdi_lib) FreeLibrary(w->gdi_lib);
    if (w->gl_lib) FreeLibrary(w->gl_lib);
    free(w);
}

const HostGpu *win32_gles_gpu(Win32Gles *w) {
    if (!w) return NULL;
    if (w->host_vk) return host_vk_native_gpu(w->host_vk);
    return w->host_gles ? host_gles_gpu(w->host_gles) : NULL;
}
