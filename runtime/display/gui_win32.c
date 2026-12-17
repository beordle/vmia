#include "gui_win32.h"

#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/instance/run_spec.h"
#include "core/linux_errno.h"
#include "darwin_virtual_display.h"
#include "display_headless.h"
#include "display_win32.h"
#include "wayland_kernel.h"

#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct Win32Gui {
    WaylandKernel *wk;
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

    int error = 0;
    WaylandOptions opts = {.debug = g->debug};
    g->wk = wayland_kernel_create(g->instance, g->files, RUN_DISPLAY_RUNTIME_DIR "/" RUN_DISPLAY_WAYLAND,
                                  &hal, &opts, &error);
    if (!g->wk) {
        snprintf(g->why, g->why_size, "cannot create Wayland compositor (%d)", error);
        SetEvent(g->ready);
        return 1;
    }

    HostDisplayCallbacks wl_cb, cb;
    wayland_compositor_callbacks(wayland_kernel_compositor(g->wk), &wl_cb);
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
        int ms = wayland_kernel_dispatch(g->wk, &moved);
        LeaveCriticalSection(&g->lock);
        if (moved) continue;
        DWORD wait_ms = (ms >= 0 && ms < 8) ? (DWORD)ms : 8;
        if (wait_ms == 0) wait_ms = 1;
        Sleep(wait_ms);
    }
    return 0;
}

Win32Gui *win32_gui_start(const char *mode, struct Instance *instance, struct KernelFiles *files,
                          int debug, char *why, size_t why_size) {
    KernelPath path;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, RUN_DISPLAY_RUNTIME_DIR, KERNEL_PATH_ENTRY, &path);
    if (!error) {
        error = kernel_files_mkdir(&path, 0700);
        kernel_path_release(&path);
    }
    if (error && error != -LINUX_EEXIST) {
        snprintf(why, why_size, "cannot make %s for --gui (%d)", RUN_DISPLAY_RUNTIME_DIR, error);
        return NULL;
    }
    if (!kernel_path_resolve(files, KERNEL_AT_FDCWD, RUN_DISPLAY_RUNTIME_DIR "/" RUN_DISPLAY_WAYLAND,
                             KERNEL_PATH_ENTRY, &path)) {
        if (path.mount && path.mount->ops && path.mount->ops->unlink)
            path.mount->ops->unlink(path.mount->fs, path.node, path.rest, 0);
        kernel_path_release(&path);
    }

    Win32Gui *g = calloc(1, sizeof(*g));
    if (!g) {
        snprintf(why, why_size, "out of memory for --gui");
        return NULL;
    }
    g->use_headless = mode && (strcmp(mode, "headless") == 0 || strcmp(mode, "headless-once") == 0);
    g->auto_close = mode && strcmp(mode, "headless-once") == 0;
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
    if (g->wk) wayland_kernel_destroy(g->wk);
    if (g->headless) headless_display_destroy(g->headless);
    if (g->w32) win32_display_destroy(g->w32);
    free(g);
}

static int win32_gui_dev_save(void *ctx, SnapshotWriter *out) {
    Win32Gui *g = ctx;
    if (!g || !g->wk) return -LINUX_EINVAL;
    EnterCriticalSection(&g->lock);
    int err = wayland_kernel_snapshot_save(g->wk, out);
    LeaveCriticalSection(&g->lock);
    return err;
}

static int win32_gui_dev_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                                 struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    Win32Gui *g = ctx;
    if (!g || !g->wk) return -LINUX_EINVAL;
    if (format_version != 1) return -LINUX_ENOTSUP;
    EnterCriticalSection(&g->lock);
    int err = wayland_kernel_snapshot_restore(g->wk, files, shared_objects, in);
    LeaveCriticalSection(&g->lock);
    return err;
}

KernelSnapshotDevice win32_gui_snapshot_device(Win32Gui *gui) {
    KernelSnapshotDevice dev = wayland_kernel_snapshot_device(gui ? gui->wk : NULL, RUN_DISPLAY_WAYLAND);
    dev.ctx = gui;
    dev.save = win32_gui_dev_save;
    dev.restore = win32_gui_dev_restore;
    return dev;
}
