#include "gui_linux.h"

#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/instance/run_spec.h"
#include "core/linux_errno.h"
#include "core/util/debug_options.h"
#include "display_headless.h"
#include "display_x11.h"
#include "screen.h"
#include "wayland_kernel.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct LinuxGui {
    WaylandKernel *wk; // NULL with wayland=off
    DisplayScreen *screen; // NULL without a screen
    HeadlessDisplay *headless;
    X11Display *x11;
    pthread_t pump_thread;
    pthread_mutex_t lock;
    int lock_init;
    _Atomic int stop;
    int pump_started;
};

const DebugOptionInfo linux_gui_debug_options[] = {
    {"wayland", NULL, "with --gui: trace the display's Wayland requests on stderr"},
    {"gui-dump-png", "FILE", "with --gui=headless: write each frame a window shows to FILE as PNG"},
    {"gui-tap", "X,Y", "with --gui=headless: click at X,Y of the first window that shows something"},
    {NULL, NULL, NULL},
};

static void *linux_gui_pump(void *arg) {
    LinuxGui *g = arg;
    while (!atomic_load(&g->stop)) {
        if (g->x11) x11_display_poll(g->x11);
        int moved = 0, ms = -1;
        pthread_mutex_lock(&g->lock);
        if (g->wk) ms = wayland_kernel_dispatch(g->wk, &moved);
        if (g->screen) {
            int refresh = display_screen_refresh(g->screen);
            if (ms < 0 || refresh < ms) ms = refresh;
        }
        pthread_mutex_unlock(&g->lock);
        if (moved) continue;
        int wait_ms = (ms >= 0 && ms < 8) ? ms : 8;
        if (wait_ms <= 0) wait_ms = 1;
        struct timespec ts = {.tv_sec = wait_ms / 1000, .tv_nsec = (long)(wait_ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

// The Wayland display's place in the guest: /run/vmia/wayland-0, made anew.
static int wayland_place(struct KernelFiles *files, char *why, size_t why_size) {
    KernelPath path;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, RUN_DISPLAY_RUNTIME_DIR, KERNEL_PATH_ENTRY, &path);
    if (!error) {
        error = kernel_files_mkdir(&path, 0700);
        kernel_path_release(&path);
    }
    if (error && error != -LINUX_EEXIST) {
        snprintf(why, why_size, "cannot make %s for --gui (%d; wayland=off serves no Wayland display)",
                 RUN_DISPLAY_RUNTIME_DIR, error);
        return error;
    }
    if (!kernel_path_resolve(files, KERNEL_AT_FDCWD, RUN_DISPLAY_RUNTIME_DIR "/" RUN_DISPLAY_WAYLAND,
                             KERNEL_PATH_ENTRY, &path)) {
        if (path.mount && path.mount->ops && path.mount->ops->unlink)
            path.mount->ops->unlink(path.mount->fs, path.node, path.rest, 0);
        kernel_path_release(&path);
    }
    return 0;
}

void linux_gui_prepare(const RunGui *settings) {
    if (!*settings->display) x11_display_preload();
}

LinuxGui *linux_gui_start(const RunGui *settings, struct Instance *instance, struct KernelFiles *files,
                          int debug, FILE *dump_png, char *why, size_t why_size) {
    if (settings->wayland && wayland_place(files, why, why_size)) return NULL;

    LinuxGui *g = calloc(1, sizeof(*g));
    if (!g) {
        snprintf(why, why_size, "out of memory for --gui");
        return NULL;
    }

    const char *mode = settings->display;
    int use_headless = strcmp(mode, "headless") == 0 || strcmp(mode, "headless-once") == 0;
    int auto_close = strcmp(mode, "headless-once") == 0;
    if (*mode && !use_headless) {
        snprintf(why, why_size, "--gui=%s is not a display of this host (headless, headless-once, or none)", mode);
        free(g);
        return NULL;
    }
    HostDisplayHal hal = {0};

    if (use_headless) {
        g->headless = headless_display_create(auto_close);
        if (!g->headless) {
            snprintf(why, why_size, "cannot create headless display");
            free(g);
            return NULL;
        }
        headless_display_set_dump(g->headless, dump_png);
        if (debug_option("gui-tap") && headless_display_set_tap(g->headless, debug_option("gui-tap"))) {
            snprintf(why, why_size, "--debug gui-tap takes X,Y");
            linux_gui_stop(g);
            return NULL;
        }
        hal = headless_display_hal(g->headless);
    } else {
        g->x11 = x11_display_create(why, why_size);
        if (!g->x11) {
            free(g);
            return NULL;
        }
        hal = x11_display_hal(g->x11);
    }

    int error = 0;
    if (settings->wayland) {
        WaylandOptions opts = {.debug = debug};
        g->wk = wayland_kernel_create(instance, files, RUN_DISPLAY_RUNTIME_DIR "/" RUN_DISPLAY_WAYLAND,
                                      &hal, &opts, &error);
        if (!g->wk) {
            snprintf(why, why_size, "cannot create Wayland compositor (%d)", error);
            linux_gui_stop(g);
            return NULL;
        }
    }
    if (settings->screen_width) {
        g->screen = display_screen_create(instance, &hal, why, why_size);
        if (!g->screen) {
            linux_gui_stop(g);
            return NULL;
        }
    }

    HostDisplayCallbacks cb = {0};
    if (g->wk) wayland_compositor_callbacks(wayland_kernel_compositor(g->wk), &cb);
    if (g->screen) {
        HostDisplayCallbacks next = cb;
        display_screen_callbacks(g->screen, g->wk ? &next : NULL, &cb);
    }
    if (g->headless) headless_display_set_callbacks(g->headless, &cb);
    if (g->x11) x11_display_set_callbacks(g->x11, &cb);

    pthread_mutex_init(&g->lock, NULL);
    g->lock_init = 1;
    if (pthread_create(&g->pump_thread, NULL, linux_gui_pump, g) != 0) {
        snprintf(why, why_size, "cannot start Wayland dispatch thread");
        linux_gui_stop(g);
        return NULL;
    }
    g->pump_started = 1;
    return g;
}

void linux_gui_stop(LinuxGui *g) {
    if (!g) return;
    atomic_store(&g->stop, 1);
    if (g->pump_started) pthread_join(g->pump_thread, NULL);
    if (g->lock_init) pthread_mutex_destroy(&g->lock);
    if (g->wk) wayland_kernel_destroy(g->wk);
    if (g->screen) display_screen_destroy(g->screen);
    if (g->headless) headless_display_destroy(g->headless);
    if (g->x11) x11_display_destroy(g->x11);
    free(g);
}

static int linux_gui_dev_save(void *ctx, SnapshotWriter *out) {
    LinuxGui *g = ctx;
    if (!g || !g->wk) return -LINUX_EINVAL;
    pthread_mutex_lock(&g->lock);
    int err = wayland_kernel_snapshot_save(g->wk, out);
    pthread_mutex_unlock(&g->lock);
    return err;
}

static int linux_gui_dev_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                                 struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    LinuxGui *g = ctx;
    if (!g || !g->wk) return -LINUX_EINVAL;
    if (format_version != 1) return -LINUX_ENOTSUP;
    pthread_mutex_lock(&g->lock);
    int err = wayland_kernel_snapshot_restore(g->wk, files, shared_objects, in);
    pthread_mutex_unlock(&g->lock);
    return err;
}

KernelSnapshotDevice linux_gui_snapshot_device(LinuxGui *gui) {
    KernelSnapshotDevice dev = wayland_kernel_snapshot_device(gui ? gui->wk : NULL, RUN_DISPLAY_WAYLAND);
    dev.ctx = gui;
    dev.save = linux_gui_dev_save;
    dev.restore = linux_gui_dev_restore;
    return dev;
}
