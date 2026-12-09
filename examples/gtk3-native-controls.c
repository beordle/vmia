/* Build with gtk+-3.0 and wayland-client. Generate the client header and
 * protocol source with wayland-scanner from the `legacy-archive` git tag
 * (`runtime/legacy/gui/wayland/protocols`). */
#include <gdk/gdkwayland.h>
#include <gtk/gtk.h>
#include <stdint.h>
#include <string.h>
#include <wayland-client.h>

#include "vmia-toplevel-controls-v1-client-protocol.h"

typedef struct {
    GtkHeaderBar *header;
    GtkWidget *spacer;
    struct vmia_toplevel_controls_manager_v1 *manager;
    struct vmia_toplevel_controls_v1 *controls;
} Sample;

static void controls_configure(void *data, struct vmia_toplevel_controls_v1 *controls,
                               uint32_t serial, int32_t x, int32_t y, int32_t width, int32_t height) {
    Sample *sample = data;
    gboolean enabled = width > 0 && height > 0;
    gtk_header_bar_set_show_close_button(sample->header, !enabled);
    if (enabled) {
        gtk_widget_set_size_request(sample->spacer, x + width, y + height);
        gtk_widget_show(sample->spacer);
    } else {
        gtk_widget_hide(sample->spacer);
    }
    vmia_toplevel_controls_v1_ack_configure(controls, serial);
    g_print("Host controls exclusion: %d,%d %dx%d\n", x, y, width, height);
}

static const struct vmia_toplevel_controls_v1_listener controls_listener = {
    .configure = controls_configure,
};

static void registry_global(void *data, struct wl_registry *registry, uint32_t name,
                            const char *interface, uint32_t version) {
    Sample *sample = data;
    if (version >= 1 && !strcmp(interface, vmia_toplevel_controls_manager_v1_interface.name))
        sample->manager = wl_registry_bind(registry, name, &vmia_toplevel_controls_manager_v1_interface, 1);
}

static void registry_remove(void *data, struct wl_registry *registry, uint32_t name) {
    (void)data;
    (void)registry;
    (void)name;
}

static const struct wl_registry_listener registry_listener = {
    .global = registry_global,
    .global_remove = registry_remove,
};

static void release_controls(GtkWidget *widget, gpointer data) {
    (void)widget;
    Sample *sample = data;
    if (sample->controls) vmia_toplevel_controls_v1_destroy(sample->controls);
    sample->controls = NULL;
}

static void request_native_controls(GtkWidget *window, Sample *sample) {
    GdkDisplay *gdk_display = gtk_widget_get_display(window);
    if (!GDK_IS_WAYLAND_DISPLAY(gdk_display)) return;
    struct wl_display *display = gdk_wayland_display_get_wl_display(gdk_display);
    struct wl_registry *registry = wl_display_get_registry(display);
    wl_registry_add_listener(registry, &registry_listener, sample);
    int rc = wl_display_roundtrip(display);
    wl_registry_destroy(registry);
    if (rc >= 0 && sample->manager) {
        struct wl_surface *surface = gdk_wayland_window_get_wl_surface(gtk_widget_get_window(window));
        sample->controls = vmia_toplevel_controls_manager_v1_get_controls(sample->manager, surface);
        vmia_toplevel_controls_v1_add_listener(sample->controls, &controls_listener, sample);
        wl_display_roundtrip(display);
    }
    if (sample->manager) vmia_toplevel_controls_manager_v1_destroy(sample->manager);
    sample->manager = NULL;
}

int main(int argc, char **argv) {
    gtk_init(&argc, &argv);
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    GtkWidget *header = gtk_header_bar_new();
    GtkWidget *spacer = gtk_fixed_new();
    Sample sample = {.header = GTK_HEADER_BAR(header), .spacer = spacer};
    gtk_window_set_title(GTK_WINDOW(window), "GTK geometry check");
    gtk_window_set_default_size(GTK_WINDOW(window), 480, 300);
    gtk_header_bar_set_title(sample.header, "GTK geometry check");
    gtk_header_bar_set_show_close_button(sample.header, TRUE);
    gtk_widget_set_no_show_all(spacer, TRUE);
    gtk_header_bar_pack_start(sample.header, spacer);
    gtk_window_set_titlebar(GTK_WINDOW(window), header);
    gtk_container_add(GTK_CONTAINER(window), gtk_label_new("Independent GTK 3 Wayland client"));
    g_signal_connect(window, "unrealize", G_CALLBACK(release_controls), &sample);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    gtk_widget_show_all(window);
    request_native_controls(window, &sample);
    gtk_main();
    return 0;
}
