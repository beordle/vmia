#include "gui_win32.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "core/instance/run_spec.h"
#include "core/linux_errno.h"
#include "darwin_virtual_display.h"
#include "display_headless.h"
#include "display_win32.h"
#include "gui.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Win32Gui {
    DisplayGui *gui; // the compositor and the screen (gui.h)
    RunGui settings;
    HeadlessDisplay *headless;
    Win32Display *w32;
    HANDLE thread;
    HANDLE ready;
    CRITICAL_SECTION lock;
    int lock_init;
    _Atomic int stop;
    int init_ok;
    int use_headless;
    int auto_close;
    int debug;
    struct Instance *instance;
    struct KernelFiles *files;
    char *why;
    size_t why_size;
};

static DWORD WINAPI win32_gui_pump(LPVOID arg) {
    Win32Gui *g = arg;
    HostDisplayHal hal = {0};
    if (g->use_headless) {
        g->headless = headless_display_create(g->auto_close);
        if (!g->headless) {
            snprintf(g->why, g->why_size, "cannot create headless display");
            SetEvent(g->ready);
            return 1;
        }
        hal = headless_display_hal(g->headless);
    } else {
        g->w32 = win32_display_create(g->why, g->why_size);
        if (!g->w32) {
            SetEvent(g->ready);
            return 1;
        }
        hal = win32_display_hal(g->w32);
    }

    // Made on this thread, the one whose message queue the windows' messages come to.
    g->gui = display_gui_create(&g->settings, g->instance, g->files, &hal, g->debug, g->why, g->why_size);
    if (!g->gui) {
        SetEvent(g->ready);
        return 1;
    }
    HostDisplayCallbacks wl_cb, cb;
    display_gui_callbacks(g->gui, &wl_cb);
    darwin_virtual_display_attach(&hal);
    darwin_virtual_display_wrap_callbacks(&wl_cb, &cb);
    if (g->headless) headless_display_set_callbacks(g->headless, &cb);
    if (g->w32) win32_display_set_callbacks(g->w32, &cb);

    g->init_ok = 1;
    SetEvent(g->ready);

    while (!atomic_load(&g->stop)) {
        if (g->w32) win32_display_poll(g->w32);
        int moved = 0;
        EnterCriticalSection(&g->lock);
        int ms = display_gui_dispatch(g->gui, &moved);
        LeaveCriticalSection(&g->lock);
        if (moved) continue;
        DWORD wait_ms = (ms >= 0 && ms < 8) ? (DWORD)ms : 8;
        if (wait_ms == 0) wait_ms = 1;
        Sleep(wait_ms);
    }
    return 0;
}

Win32Gui *win32_gui_start(const char *gui, struct Instance *instance, struct KernelFiles *files,
                          int debug, char *why, size_t why_size) {
    RunGui settings;
    if (run_gui_parse(gui ? gui : "", &settings, why, why_size)) return NULL;
    const char *mode = settings.display;
    if (*mode && strcmp(mode, "headless") && strcmp(mode, "headless-once")) {
        snprintf(why, why_size, "--gui=%s is not a display of this host (headless, headless-once, or none)", mode);
        return NULL;
    }
    Win32Gui *g = calloc(1, sizeof(*g));
    if (!g) {
        snprintf(why, why_size, "out of memory for --gui");
        return NULL;
    }
    g->settings = settings;
    g->use_headless = *mode != 0;
    g->auto_close = strcmp(mode, "headless-once") == 0;
    g->debug = debug;
    g->instance = instance;
    g->files = files;
    g->why = why;
    g->why_size = why_size;
    InitializeCriticalSection(&g->lock);
    g->lock_init = 1;
    g->ready = CreateEventW(NULL, TRUE, FALSE, NULL);
    if (!g->ready) {
        free(g);
        return NULL;
    }
    g->thread = CreateThread(NULL, 0, win32_gui_pump, g, 0, NULL);
    if (!g->thread) {
        CloseHandle(g->ready);
        free(g);
        return NULL;
    }
    WaitForSingleObject(g->ready, INFINITE);
    if (!g->init_ok) {
        win32_gui_stop(g);
        return NULL;
    }
    return g;
}

void win32_gui_stop(Win32Gui *g) {
    if (!g) return;
    darwin_virtual_display_detach();
    atomic_store(&g->stop, 1);
    if (g->thread) {
        WaitForSingleObject(g->thread, INFINITE);
        CloseHandle(g->thread);
    }
    if (g->ready) CloseHandle(g->ready);
    if (g->lock_init) DeleteCriticalSection(&g->lock);
    display_gui_destroy(g->gui);
    if (g->headless) headless_display_destroy(g->headless);
    if (g->w32) win32_display_destroy(g->w32);
    free(g);
}

static int win32_gui_dev_save(void *ctx, SnapshotWriter *out) {
    Win32Gui *g = ctx;
    WaylandKernel *wk = display_gui_wayland(g ? g->gui : NULL);
    if (!wk) return -LINUX_EINVAL;
    EnterCriticalSection(&g->lock);
    int err = wayland_kernel_snapshot_save(wk, out);
    LeaveCriticalSection(&g->lock);
    return err;
}

static int win32_gui_dev_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                                 struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    Win32Gui *g = ctx;
    WaylandKernel *wk = display_gui_wayland(g ? g->gui : NULL);
    if (!wk) return -LINUX_EINVAL;
    if (format_version != 1) return -LINUX_ENOTSUP;
    EnterCriticalSection(&g->lock);
    int err = wayland_kernel_snapshot_restore(wk, files, shared_objects, in);
    LeaveCriticalSection(&g->lock);
    return err;
}

KernelSnapshotDevice win32_gui_snapshot_device(Win32Gui *gui) {
    KernelSnapshotDevice dev = wayland_kernel_snapshot_device(display_gui_wayland(gui ? gui->gui : NULL), RUN_DISPLAY_WAYLAND);
    dev.ctx = gui;
    dev.save = win32_gui_dev_save;
    dev.restore = win32_gui_dev_restore;
    return dev;
}
