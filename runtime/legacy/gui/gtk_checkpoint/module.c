#define _POSIX_C_SOURCE 200809L

#include "control.h"

#include <dlfcn.h>
#include <fcntl.h>
#include <stdio.h>
#include <time.h>
#include <unistd.h>

// Stable GTK 3 and GLib C entry points. The module resolves them from the
// GTK application that loads it, including when building a guest on a Mac.
typedef struct _GdkDisplay GdkDisplay;
typedef struct _GdkDisplayManager GdkDisplayManager;
typedef struct _GdkScreen GdkScreen;
typedef struct _GtkWindow GtkWindow;
typedef struct _GList {
    void *data;
    struct _GList *next, *prev;
} GList;

typedef struct _GdkCursor GdkCursor;
typedef struct _GdkDevice GdkDevice;
typedef struct _GdkWindow GdkWindow;
typedef struct _cairo_surface cairo_surface_t;

static struct {
    unsigned (*g_timeout_add)(unsigned, int (*)(void *), void *);
    void *(*g_object_ref)(void *);
    void (*g_object_unref)(void *);
    void (*g_list_free)(GList *);
    GdkDisplay *(*gdk_display_get_default)(void);
    GdkDisplay *(*gdk_display_open)(const char *);
    void (*gdk_display_close)(GdkDisplay *);
    GdkScreen *(*gdk_display_get_default_screen)(GdkDisplay *);
    GdkDisplayManager *(*gdk_display_manager_get)(void);
    void (*gdk_display_manager_set_default_display)(GdkDisplayManager *, GdkDisplay *);
    GdkDisplay *(*gdk_screen_get_display)(GdkScreen *);
    GList *(*gtk_window_list_toplevels)(void);
    GdkScreen *(*gtk_window_get_screen)(GtkWindow *);
    void (*gtk_window_set_screen)(GtkWindow *, GdkScreen *);
    void (*gtk_window_get_size)(GtkWindow *, int *, int *);
    void (*gtk_window_resize)(GtkWindow *, int, int);
    GdkDisplay *(*gdk_window_get_display)(GdkWindow *);
    GdkDisplay *(*gdk_cursor_get_display)(GdkCursor *);
    int (*gdk_cursor_get_cursor_type)(GdkCursor *);
    GdkCursor *(*gdk_cursor_new_for_display)(GdkDisplay *, int);
    cairo_surface_t *(*gdk_cursor_get_surface)(GdkCursor *, double *, double *);
    GdkCursor *(*gdk_cursor_new_from_surface)(GdkDisplay *, cairo_surface_t *, double, double);
    void (*cairo_surface_destroy)(cairo_surface_t *);
} gtk;

static int bind_gtk(void) {
#define BIND(name) do { gtk.name = dlsym(RTLD_DEFAULT, #name); if (!gtk.name) return 0; } while (0)
    BIND(g_timeout_add);
    BIND(g_object_ref);
    BIND(g_object_unref);
    BIND(g_list_free);
    BIND(gdk_display_get_default);
    BIND(gdk_display_open);
    BIND(gdk_display_close);
    BIND(gdk_display_get_default_screen);
    BIND(gdk_display_manager_get);
    BIND(gdk_display_manager_set_default_display);
    BIND(gdk_screen_get_display);
    BIND(gtk_window_list_toplevels);
    BIND(gtk_window_get_screen);
    BIND(gtk_window_set_screen);
    BIND(gtk_window_get_size);
    BIND(gtk_window_resize);
    BIND(gdk_window_get_display);
    BIND(gdk_cursor_get_display);
    BIND(gdk_cursor_get_cursor_type);
    BIND(gdk_cursor_new_for_display);
    BIND(gdk_cursor_get_surface);
    BIND(gdk_cursor_new_from_surface);
    BIND(cairo_surface_destroy);
#undef BIND
    return 1;
}

static GdkDisplay *previous_display;

// A toolkit such as wxGTK can keep its own reference to a cursor from the
// previous display. Recreate the cursor before asking GDK to apply it.
static GdkCursor *cursor_for_window(GdkWindow *window, GdkCursor *cursor) {
    if (!previous_display || !window || !cursor || gtk.gdk_cursor_get_display(cursor) != previous_display ||
        gtk.gdk_window_get_display(window) == previous_display) return cursor;
    GdkDisplay *display = gtk.gdk_window_get_display(window);
    int type = gtk.gdk_cursor_get_cursor_type(cursor);
    if (type >= 0) return gtk.gdk_cursor_new_for_display(display, type);
    double x = 0, y = 0;
    cairo_surface_t *surface = gtk.gdk_cursor_get_surface(cursor, &x, &y);
    if (!surface) return NULL;
    GdkCursor *replacement = gtk.gdk_cursor_new_from_surface(display, surface, x, y);
    gtk.cairo_surface_destroy(surface);
    return replacement;
}

void gdk_window_set_cursor(GdkWindow *window, GdkCursor *cursor) {
    void (*install)(GdkWindow *, GdkCursor *) = dlsym(RTLD_NEXT, "gdk_window_set_cursor");
    if (!install) return;
    GdkCursor *local = cursor_for_window(window, cursor);
    install(window, local);
    if (local && local != cursor) gtk.g_object_unref(local);
}

void gdk_window_set_device_cursor(GdkWindow *window, GdkDevice *device, GdkCursor *cursor) {
    void (*install)(GdkWindow *, GdkDevice *, GdkCursor *) = dlsym(RTLD_NEXT, "gdk_window_set_device_cursor");
    if (!install) return;
    GdkCursor *local = cursor_for_window(window, cursor);
    install(window, device, local);
    if (local && local != cursor) gtk.g_object_unref(local);
}

#define LOADED VMIA_GTK_CHECKPOINT_GUEST_DIR "/" VMIA_GTK_LOADED
#define CAPTURE VMIA_GTK_CHECKPOINT_GUEST_DIR "/" VMIA_GTK_CAPTURE
#define PARKED VMIA_GTK_CHECKPOINT_GUEST_DIR "/" VMIA_GTK_PARKED
#define RESTORE VMIA_GTK_CHECKPOINT_GUEST_DIR "/" VMIA_GTK_RESTORE

static int touch(const char *path) {
    int fd = open(path, O_WRONLY | O_CREAT | O_CLOEXEC, 0600);
    if (fd < 0) return -1;
    return close(fd);
}

static void reconnect_windows(void) {
    GdkDisplay *old = gtk.gdk_display_get_default();
    GdkDisplay *replacement = gtk.gdk_display_open(NULL);
    if (!replacement || !old) {
        fputs("vmia: GTK could not reopen its Wayland display\n", stderr);
        return;
    }
    previous_display = gtk.g_object_ref(old);
    GdkScreen *screen = gtk.gdk_display_get_default_screen(replacement);
    GList *windows = gtk.gtk_window_list_toplevels();
    for (GList *item = windows; item; item = item->next) gtk.g_object_ref(item->data);
    gtk.gdk_display_manager_set_default_display(gtk.gdk_display_manager_get(), replacement);
    unsigned moved = 0;
    for (GList *item = windows; item; item = item->next) {
        GtkWindow *window = item->data;
        GdkScreen *current = gtk.gtk_window_get_screen(window);
        if (current && gtk.gdk_screen_get_display(current) == old) {
            int width, height;
            gtk.gtk_window_get_size(window, &width, &height);
            gtk.gtk_window_set_screen(window, screen);
            if (width > 0 && height > 0) gtk.gtk_window_resize(window, width, height);
            ++moved;
        }
        gtk.g_object_unref(window);
    }
    gtk.g_list_free(windows);
    gtk.gdk_display_close(old);
    fprintf(stderr, "vmia: GTK moved %u windows to the restored Wayland display\n", moved);
}

static int checkpoint_tick(void *unused) {
    (void)unused;
    if (access(CAPTURE, F_OK) || touch(PARKED)) return 1;
    // This callback runs on GTK's main thread. It must stay on its stack
    // until either the original instance rolls back or the new one is ready.
    const struct timespec period = {.tv_nsec = 10000000};
    while (!access(CAPTURE, F_OK)) nanosleep(&period, NULL);
    unlink(PARKED);
    if (!access(RESTORE, F_OK)) reconnect_windows();
    return 1;
}

void gtk_module_init(int *argc, char ***argv) {
    (void)argc;
    (void)argv;
    if (bind_gtk() && !touch(LOADED)) gtk.g_timeout_add(60, checkpoint_tick, NULL);
}
