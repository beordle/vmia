#include "gui_linux.h"

#include "core/instance/run_spec.h"
#include "core/linux_errno.h"
#include "darwin_virtual_display.h"
#include "core/util/debug_options.h"
#include "display_headless.h"
#include "display_x11.h"
#include "gui.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct LinuxGui {
    DisplayGui *gui; // the compositor and the screen (gui.h)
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
        int moved = 0;
        pthread_mutex_lock(&g->lock);
        int ms = display_gui_dispatch(g->gui, &moved);
        pthread_mutex_unlock(&g->lock);
        if (moved) continue;
        int cap = (g->x11 || display_gui_wayland(g->gui)) ? 8 : 100;
        int wait_ms = (ms >= 0 && ms < cap) ? ms : cap;
        if (wait_ms <= 0) wait_ms = 1;
        struct timespec ts = {.tv_sec = wait_ms / 1000, .tv_nsec = (long)(wait_ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

void linux_gui_prepare(const RunGui *settings) {
    if (!*settings->display) x11_display_preload();
}

LinuxGui *linux_gui_start(const RunGui *settings, struct Instance *instance, struct KernelFiles *files,
                          int debug, FILE *dump_png, char *why, size_t why_size) {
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

    g->gui = display_gui_create(settings, instance, files, &hal, debug, why, why_size);
    if (!g->gui) {
        linux_gui_stop(g);
        return NULL;
    }
    HostDisplayCallbacks wl_cb, cb;
    display_gui_callbacks(g->gui, &wl_cb);
    darwin_virtual_display_attach(&hal);
    darwin_virtual_display_wrap_callbacks(&wl_cb, &cb);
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
    darwin_virtual_display_detach();
    atomic_store(&g->stop, 1);
    if (g->pump_started) pthread_join(g->pump_thread, NULL);
    if (g->lock_init) pthread_mutex_destroy(&g->lock);
    display_gui_destroy(g->gui);
    if (g->headless) headless_display_destroy(g->headless);
    if (g->x11) x11_display_destroy(g->x11);
    free(g);
}

static int linux_gui_dev_save(void *ctx, SnapshotWriter *out) {
    LinuxGui *g = ctx;
    WaylandKernel *wk = g ? display_gui_wayland(g->gui) : NULL;
    if (!g || !wk) return -LINUX_EINVAL;
    pthread_mutex_lock(&g->lock);
    int err = wayland_kernel_snapshot_save(wk, out);
    pthread_mutex_unlock(&g->lock);
    return err;
}

static int linux_gui_dev_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                                 struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    LinuxGui *g = ctx;
    WaylandKernel *wk = g ? display_gui_wayland(g->gui) : NULL;
    if (!g || !wk) return -LINUX_EINVAL;
    if (format_version != 1) return -LINUX_ENOTSUP;
    pthread_mutex_lock(&g->lock);
    int err = wayland_kernel_snapshot_restore(wk, files, shared_objects, in);
    pthread_mutex_unlock(&g->lock);
    return err;
}

KernelSnapshotDevice linux_gui_snapshot_device(LinuxGui *gui) {
    WaylandKernel *wk = display_gui_wayland(gui ? gui->gui : NULL);
    if (!wk) return (KernelSnapshotDevice){0};
    KernelSnapshotDevice dev = wayland_kernel_snapshot_device(wk, RUN_DISPLAY_WAYLAND);
    dev.ctx = gui;
    dev.save = linux_gui_dev_save;
    dev.restore = linux_gui_dev_restore;
    return dev;
}
