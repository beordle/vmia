#include <gtk/gtk.h>

static const GtkTargetEntry targets[] = {{"text/uri-list", 0, 0}};
static const char *source;

static void supply(GtkWidget *widget, GdkDragContext *context, GtkSelectionData *selection,
                   guint info, guint time, gpointer data) {
    (void)widget; (void)context; (void)info; (void)time; (void)data;
    g_autofree char *uri = g_filename_to_uri(source, NULL, NULL);
    char *locations[] = {uri, NULL};
    gtk_selection_data_set_uris(selection, locations);
}

static void receive(GtkWidget *widget, GdkDragContext *context, gint x, gint y,
                    GtkSelectionData *selection, guint info, guint time, gpointer data) {
    (void)widget; (void)x; (void)y; (void)info; (void)data;
    g_auto(GStrv) uris = gtk_selection_data_get_uris(selection);
    gboolean copied = FALSE;
    if (uris && uris[0] && !uris[1]) {
        g_autofree char *local = g_filename_from_uri(uris[0], NULL, NULL);
        if (local && g_str_has_prefix(local, "/run/vmia-drops/")) {
            char *command[] = {"/bin/cp", "-R", local, "/root/returned", NULL};
            int status = 0;
            copied = g_spawn_sync(NULL, command, NULL, 0, NULL, NULL, NULL, NULL, &status, NULL) &&
                     g_spawn_check_wait_status(status, NULL);
        }
    }
    g_print("gui-check: return %d\n", copied);
    gtk_drag_finish(context, copied, FALSE, time);
}

static gboolean show_menu(GtkWidget *widget, GdkEventButton *event, gpointer menu) {
    (void)widget;
    if (event->button != GDK_BUTTON_SECONDARY) return FALSE;
    gtk_menu_popup_at_pointer(GTK_MENU(menu), (GdkEvent *)event);
    return TRUE;
}

static void menu_selected(GtkMenuItem *item, gpointer data) {
    (void)item; (void)data;
    g_print("gui-check: menu activated\n");
}

static gboolean confirm_close(GtkWidget *parent, GdkEvent *event, gpointer data) {
    (void)event; (void)data;
    GtkWidget *dialog = gtk_message_dialog_new(GTK_WINDOW(parent), GTK_DIALOG_MODAL, GTK_MESSAGE_QUESTION,
                                               GTK_BUTTONS_NONE, "Save changes?");
    gtk_window_set_title(GTK_WINDOW(dialog), "VMIA Save Changes");
    GtkWidget *cancel = gtk_dialog_add_button(GTK_DIALOG(dialog), "Cancel", GTK_RESPONSE_CANCEL);
    GtkWidget *save = gtk_dialog_add_button(GTK_DIALOG(dialog), "Save", GTK_RESPONSE_ACCEPT);
    gtk_dialog_set_default_response(GTK_DIALOG(dialog), GTK_RESPONSE_ACCEPT);
    GtkAccelGroup *shortcuts = gtk_accel_group_new();
    gtk_window_add_accel_group(GTK_WINDOW(dialog), shortcuts);
    gtk_widget_add_accelerator(cancel, "clicked", shortcuts, GDK_KEY_c, GDK_CONTROL_MASK, GTK_ACCEL_VISIBLE);
    gtk_widget_add_accelerator(save, "clicked", shortcuts, GDK_KEY_s, GDK_CONTROL_MASK, GTK_ACCEL_VISIBLE);
    g_object_unref(shortcuts);
    int response = gtk_dialog_run(GTK_DIALOG(dialog));
    gtk_widget_destroy(dialog);
    if (response != GTK_RESPONSE_ACCEPT) {
        g_print("gui-check: close cancelled\n");
        return TRUE;
    }
    if (!g_file_set_contents("/root/saved", "saved\n", -1, NULL)) g_error("Could not save fixture");
    g_print("gui-check: saved\n");
    return FALSE;
}

int main(int argc, char **argv) {
    gtk_init(&argc, &argv);
    if (argc != 2) return 2;
    source = argv[1];
    GtkWidget *window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(window), "VMIA GTK Desktop Check");
    gtk_window_set_default_size(GTK_WINDOW(window), 580, 390);
    GtkWidget *header = gtk_header_bar_new();
    gtk_header_bar_set_title(GTK_HEADER_BAR(header), "VMIA GTK Desktop Check");
    gtk_header_bar_set_show_close_button(GTK_HEADER_BAR(header), TRUE);
    gtk_window_set_titlebar(GTK_WINDOW(window), header);

    GtkWidget *area = gtk_event_box_new();
    gtk_widget_add_events(area, GDK_BUTTON_PRESS_MASK);
    gtk_container_add(GTK_CONTAINER(window), area);
    gtk_container_add(GTK_CONTAINER(area), gtk_label_new("Drag the folder to Finder or right-click for the menu"));
    GtkWidget *menu = gtk_menu_new();
    GtkWidget *item = gtk_menu_item_new_with_label("Verify menu action");
    gtk_menu_shell_append(GTK_MENU_SHELL(menu), item);
    gtk_menu_attach_to_widget(GTK_MENU(menu), area, NULL);
    gtk_widget_show_all(menu);
    g_signal_connect(area, "button-press-event", G_CALLBACK(show_menu), menu);
    g_signal_connect(item, "activate", G_CALLBACK(menu_selected), NULL);
    gtk_drag_source_set(area, GDK_BUTTON1_MASK, targets, G_N_ELEMENTS(targets), GDK_ACTION_COPY);
    gtk_drag_source_set_icon_name(area, "folder");
    gtk_drag_dest_set(area, GTK_DEST_DEFAULT_ALL, targets, G_N_ELEMENTS(targets), GDK_ACTION_COPY);
    g_signal_connect(area, "drag-data-get", G_CALLBACK(supply), NULL);
    g_signal_connect(area, "drag-data-received", G_CALLBACK(receive), NULL);
    g_signal_connect(window, "delete-event", G_CALLBACK(confirm_close), NULL);
    g_signal_connect(window, "destroy", G_CALLBACK(gtk_main_quit), NULL);
    gtk_widget_show_all(window);
    gtk_main();
    return 0;
}
