#include "gui_darwin.h"

#include "core/fd/files.h"
#include "core/fd/sys_file.h"
#include "core/instance/run_spec.h"
#include "core/linux_errno.h"
#include "core/util/debug_options.h"
#include "darwin_virtual_display.h"
#include "display_headless.h"
#include "wayland_kernel.h"
#ifdef VMIA_HAS_COCOA
#include "display_cocoa.h"
#endif

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

struct DarwinGui {
    WaylandKernel *wk;
    HeadlessDisplay *headless;
#ifdef VMIA_HAS_COCOA
    CocoaDisplay *cocoa;
#endif
    pthread_t pump_thread;
    pthread_mutex_t lock;
    int lock_init;
    _Atomic int stop;
    int pump_started;
};

static void *gui_pump_main(void *arg) {
    DarwinGui *g = arg;
    while (!atomic_load(&g->stop)) {
        int moved = 0;
        pthread_mutex_lock(&g->lock);
        int ms = wayland_kernel_dispatch(g->wk, &moved);
        pthread_mutex_unlock(&g->lock);
        if (moved) continue;
        int wait_ms = (ms >= 0 && ms < 8) ? ms : 8;
        if (wait_ms <= 0) wait_ms = 1;
        struct timespec ts = {.tv_sec = wait_ms / 1000, .tv_nsec = (long)(wait_ms % 1000) * 1000000L};
        nanosleep(&ts, NULL);
    }
    return NULL;
}

static DarwinGui *start_with_hal(DarwinGui *g, const HostDisplayHal *hal, struct Instance *instance,
                                 struct KernelFiles *files, int debug, HostDisplayCallbacks *out_callbacks,
                                 char *why, size_t why_size) {
    KernelPath path;
    int error = kernel_path_resolve(files, KERNEL_AT_FDCWD, RUN_DISPLAY_RUNTIME_DIR, KERNEL_PATH_ENTRY, &path);
    if (!error) {
        error = kernel_files_mkdir(&path, 0700);
        kernel_path_release(&path);
    }
    if (error && error != -LINUX_EEXIST) {
        snprintf(why, why_size, "cannot make %s for --gui (%d)", RUN_DISPLAY_RUNTIME_DIR, error);
        darwin_gui_stop(g);
        return NULL;
    }
    if (!kernel_path_resolve(files, KERNEL_AT_FDCWD, RUN_DISPLAY_RUNTIME_DIR "/" RUN_DISPLAY_WAYLAND,
                             KERNEL_PATH_ENTRY, &path)) {
        if (path.mount && path.mount->ops && path.mount->ops->unlink)
            path.mount->ops->unlink(path.mount->fs, path.node, path.rest, 0);
        kernel_path_release(&path);
    }

    WaylandOptions opts = {.debug = debug};
    g->wk = wayland_kernel_create(instance, files, RUN_DISPLAY_RUNTIME_DIR "/" RUN_DISPLAY_WAYLAND,
                                  hal, &opts, &error);
    if (!g->wk) {
        snprintf(why, why_size, "cannot create Wayland compositor (%d)", error);
        darwin_gui_stop(g);
        return NULL;
    }

    HostDisplayCallbacks wl_cb, cb;
    wayland_compositor_callbacks(wayland_kernel_compositor(g->wk), &wl_cb);
    darwin_virtual_display_attach(hal);
    darwin_virtual_display_wrap_callbacks(&wl_cb, &cb);
    if (g->headless) headless_display_set_callbacks(g->headless, &cb);
#ifdef VMIA_HAS_COCOA
    if (g->cocoa) cocoa_display_set_callbacks(g->cocoa, &cb);
#endif
    if (out_callbacks) *out_callbacks = cb;

    pthread_mutex_init(&g->lock, NULL);
    g->lock_init = 1;
    if (pthread_create(&g->pump_thread, NULL, gui_pump_main, g) != 0) {
        snprintf(why, why_size, "cannot start Wayland dispatch thread");
        darwin_gui_stop(g);
        return NULL;
    }
    g->pump_started = 1;
    return g;
}

DarwinGui *darwin_gui_start_hal(const HostDisplayHal *hal, struct Instance *instance, struct KernelFiles *files,
                                int debug, HostDisplayCallbacks *out_callbacks, char *why, size_t why_size) {
    if (!hal) {
        snprintf(why, why_size, "missing display HAL for --gui");
        return NULL;
    }
    DarwinGui *g = calloc(1, sizeof(*g));
    if (!g) {
        snprintf(why, why_size, "out of memory for --gui");
        return NULL;
    }
    return start_with_hal(g, hal, instance, files, debug, out_callbacks, why, why_size);
}

const DebugOptionInfo darwin_gui_debug_options[] = {
    {"wayland", NULL, "with --gui: trace the display's Wayland requests on stderr"},
    {"gui-dump-png", "FILE", "with --gui or --gui=framebuffer on a Mac: write each frame the window shows to FILE as PNG"},
    {NULL, NULL, NULL},
};

DarwinGui *darwin_gui_start(const char *mode, struct Instance *instance, struct KernelFiles *files,
                            int debug, char *why, size_t why_size) {
    DarwinGui *g = calloc(1, sizeof(*g));
    if (!g) {
        snprintf(why, why_size, "out of memory for --gui");
        return NULL;
    }

    int use_headless = mode && (strcmp(mode, "headless") == 0 || strcmp(mode, "headless-once") == 0);
    int auto_close = mode && strcmp(mode, "headless-once") == 0;
    HostDisplayHal hal = {0};

    if (use_headless) {
        g->headless = headless_display_create(auto_close);
        if (!g->headless) {
            snprintf(why, why_size, "cannot create headless display");
            free(g);
            return NULL;
        }
        hal = headless_display_hal(g->headless);
    } else {
#ifdef VMIA_HAS_COCOA
        g->cocoa = cocoa_display_create(debug_option("gui-dump-png"));
        if (!g->cocoa) {
            snprintf(why, why_size, "cannot create Cocoa display");
            free(g);
            return NULL;
        }
        hal = cocoa_display_hal(g->cocoa);
#else
        snprintf(why, why_size, "native Cocoa display not compiled in (use --gui=headless or supply display_hal)");
        free(g);
        return NULL;
#endif
    }

    return start_with_hal(g, &hal, instance, files, debug, NULL, why, why_size);
}

void darwin_gui_stop(DarwinGui *g) {
    if (!g) return;
    darwin_virtual_display_detach();
    atomic_store(&g->stop, 1);
    if (g->pump_started) pthread_join(g->pump_thread, NULL);
    if (g->lock_init) pthread_mutex_destroy(&g->lock);
    if (g->wk) wayland_kernel_destroy(g->wk);
    if (g->headless) headless_display_destroy(g->headless);
#ifdef VMIA_HAS_COCOA
    if (g->cocoa) {
        cocoa_display_stop(g->cocoa);
        cocoa_display_destroy(g->cocoa);
    }
#endif
    free(g);
}

int darwin_gui_needs_main_loop(const DarwinGui *g) {
#ifdef VMIA_HAS_COCOA
    return g && g->cocoa != NULL;
#else
    (void)g;
    return 0;
#endif
}

void darwin_gui_run_main_loop(DarwinGui *g) {
#ifdef VMIA_HAS_COCOA
    if (g && g->cocoa) cocoa_display_run(g->cocoa);
#else
    (void)g;
#endif
}

void darwin_gui_quit_main_loop(DarwinGui *g) {
#ifdef VMIA_HAS_COCOA
    if (g && g->cocoa) cocoa_display_stop(g->cocoa);
#else
    (void)g;
#endif
}

static int darwin_gui_dev_save(void *ctx, SnapshotWriter *out) {
    DarwinGui *g = ctx;
    if (!g || !g->wk) return -LINUX_EINVAL;
    pthread_mutex_lock(&g->lock);
    int err = wayland_kernel_snapshot_save(g->wk, out);
    pthread_mutex_unlock(&g->lock);
    return err;
}

static int darwin_gui_dev_restore(void *ctx, uint16_t format_version, const struct KernelFiles *files,
                                  struct KernelSnapshotObject **shared_objects, SnapshotReader *in) {
    DarwinGui *g = ctx;
    if (!g || !g->wk) return -LINUX_EINVAL;
    if (format_version != 1) return -LINUX_ENOTSUP;
    pthread_mutex_lock(&g->lock);
    int err = wayland_kernel_snapshot_restore(g->wk, files, shared_objects, in);
    pthread_mutex_unlock(&g->lock);
    return err;
}

KernelSnapshotDevice darwin_gui_snapshot_device(DarwinGui *gui) {
    KernelSnapshotDevice dev = wayland_kernel_snapshot_device(gui ? gui->wk : NULL, RUN_DISPLAY_WAYLAND);
    dev.ctx = gui;
    dev.save = darwin_gui_dev_save;
    dev.restore = darwin_gui_dev_restore;
    return dev;
}
