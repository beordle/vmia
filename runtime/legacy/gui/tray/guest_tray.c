// The guest owns its D-Bus connection and speaks StatusNotifierItem and DBusMenu.
#include "../../core/desktop_tray.h"

#include <gio/gio.h>
#include <glib-unix.h>
#include <errno.h>
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>

#define WATCHER "org.kde.StatusNotifierWatcher"
#define ITEM "org.kde.StatusNotifierItem"
#define MENU "com.canonical.dbusmenu"
#define DBUS "org.freedesktop.DBus"
#define WATCHER_PATH "/StatusNotifierWatcher"
#define HOST_SOCKET "/tmp/vmia-tray"

typedef struct {
    char *name, *owner, *path, *menu;
    uint32_t id, revision;
    gboolean dirty;
} Registration;

typedef struct {
    GDBusConnection *bus;
    GMainLoop *loop;
    int socket;
    guint input, refresh;
    size_t received;
    struct { VmiaTrayHeader header; VmiaTrayAction action; } request;
    uint32_t next_id;
    int status;
    VmiaTray model;
    Registration registrations[VMIA_TRAY_ITEMS];
} Session;

static const char watcher_xml[] =
    "<node><interface name='" WATCHER "'>"
    "<method name='RegisterStatusNotifierItem'><arg type='s' direction='in'/></method>"
    "<property name='RegisteredStatusNotifierItems' type='as' access='read'/>"
    "<property name='IsStatusNotifierHostRegistered' type='b' access='read'/>"
    "<property name='ProtocolVersion' type='i' access='read'/>"
    "<signal name='StatusNotifierItemRegistered'><arg type='s'/></signal>"
    "<signal name='StatusNotifierItemUnregistered'><arg type='s'/></signal>"
    "</interface></node>";

static GVariant *call(Session *s, const char *peer, const char *path, const char *iface,
                      const char *method, GVariant *args, const char *result) {
    return g_dbus_connection_call_sync(s->bus, peer, path, iface, method, args, G_VARIANT_TYPE(result),
                                       G_DBUS_CALL_FLAGS_NO_AUTO_START, 400, NULL, NULL);
}

static int write_all(int socket, const void *payload, size_t size) {
    const uint8_t *p = payload;
    while (size) {
        ssize_t n = send(socket, p, size, MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR) continue;
        if (n <= 0) return 0;
        p += n;
        size -= (size_t)n;
    }
    return 1;
}

static void disconnect_host(Session *s) {
    if (s->input) { g_source_remove(s->input); s->input = 0; }
    if (s->socket >= 0) { close(s->socket); s->socket = -1; }
}

static void publish(Session *s, VmiaTrayOpcode op, const void *payload, uint32_t size) {
    VmiaTrayHeader header = {VMIA_TRAY_MAGIC, op, size};
    if (s->socket >= 0 && (!write_all(s->socket, &header, sizeof(header)) ||
                           !write_all(s->socket, payload, size))) disconnect_host(s);
}

static gboolean append_rows(VmiaTrayItem *item, GVariant *node, int32_t parent, unsigned depth) {
    if (depth > 7 || !g_variant_is_of_type(node, G_VARIANT_TYPE("(ia{sv}av)"))) return FALSE;
    g_autoptr(GVariant) children = g_variant_get_child_value(node, 2);
    GVariantIter iter;
    g_variant_iter_init(&iter, children);
    GVariant *wrapped;
    while ((wrapped = g_variant_iter_next_value(&iter))) {
        g_autoptr(GVariant) value = wrapped;
        if (item->menu_count == VMIA_TRAY_MENU_ROWS) break;
        g_autoptr(GVariant) child = g_variant_get_variant(value);
        if (!g_variant_is_of_type(child, G_VARIANT_TYPE("(ia{sv}av)"))) continue;
        int32_t id;
        g_autoptr(GVariant) properties = NULL, nested = NULL;
        g_variant_get(child, "(i@a{sv}@av)", &id, &properties, &nested);
        gboolean visible = TRUE, enabled = TRUE;
        g_variant_lookup(properties, "visible", "b", &visible);
        if (!visible) continue;
        g_variant_lookup(properties, "enabled", "b", &enabled);
        const char *label = "", *type = "", *display = "";
        int32_t checked = 0;
        g_variant_lookup(properties, "label", "&s", &label);
        g_variant_lookup(properties, "type", "&s", &type);
        g_variant_lookup(properties, "children-display", "&s", &display);
        g_variant_lookup(properties, "toggle-state", "i", &checked);
        gboolean submenu = !strcmp(display, "submenu") || g_variant_n_children(nested) > 0;
        uint32_t index = item->menu_count++;
        VmiaTrayMenuRow *row = &item->menu[index];
        row->id = id;
        row->parent = parent;
        row->flags = (!enabled ? VMIA_TRAY_MENU_DISABLED : 0) |
                     (!strcmp(type, "separator") ? VMIA_TRAY_MENU_SEPARATOR : 0) |
                     (checked == 1 ? VMIA_TRAY_MENU_CHECKED : 0) |
                     (submenu ? VMIA_TRAY_MENU_SUBMENU : 0);
        // DBusMenu marks mnemonics with underscores; double underscores represent a literal.
        size_t copied = 0;
        for (size_t j = 0; label[j] && copied + 1 < sizeof(row->label); ++j) {
            if (label[j] == '_' && label[++j] != '_') {
                if (!label[j]) break;
            }
            row->label[copied++] = label[j];
        }
        const char *end = NULL;
        if (!g_utf8_validate(row->label, -1, &end)) row->label[end - row->label] = '\0';
        if (submenu) append_rows(item, child, (int32_t)index, depth + 1);
    }
    return TRUE;
}

static void read_icon(VmiaTrayItem *item, GVariant *properties, const char *name) {
    g_autoptr(GVariant) icons = g_variant_lookup_value(properties, name, G_VARIANT_TYPE("a(iiay)"));
    if (!icons) return;
    GVariantIter iter;
    g_variant_iter_init(&iter, icons);
    int32_t width, height;
    GVariant *data;
    uint32_t best = 0;
    while (g_variant_iter_next(&iter, "(ii@ay)", &width, &height, &data)) {
        g_autoptr(GVariant) pixels = data;
        if (width <= 0 || height <= 0 || width > 512 || height > 512) continue;
        size_t size;
        const uint8_t *argb = g_variant_get_fixed_array(pixels, &size, 1);
        uint32_t area = (uint32_t)width * (uint32_t)height;
        if (size != 4 * area || area <= best) continue;
        best = area;
        uint32_t longest = (uint32_t)MAX(width, height);
        item->width = longest <= VMIA_TRAY_ICON_EDGE ? (uint32_t)width :
            MAX(1u, (uint32_t)width * VMIA_TRAY_ICON_EDGE / longest);
        item->height = longest <= VMIA_TRAY_ICON_EDGE ? (uint32_t)height :
            MAX(1u, (uint32_t)height * VMIA_TRAY_ICON_EDGE / longest);
        memset(item->rgba, 0, sizeof(item->rgba));
        for (uint32_t y = 0; y < item->height; ++y) {
            for (uint32_t x = 0; x < item->width; ++x) {
                const uint8_t *src = argb + 4 * ((y * (uint32_t)height / item->height) * (uint32_t)width +
                                                x * (uint32_t)width / item->width);
                uint8_t *dst = item->rgba + 4 * (y * item->width + x);
                dst[0] = src[1]; dst[1] = src[2]; dst[2] = src[3]; dst[3] = src[0];
            }
        }
    }
}

static void hide(Session *s, Registration *r) {
    if (vmia_tray_remove(&s->model, r->id)) publish(s, VMIA_TRAY_REMOVE, &r->id, sizeof(r->id));
}

static void refresh_item(Session *s, Registration *r) {
    g_autoptr(GVariant) result = call(s, r->owner, r->path, "org.freedesktop.DBus.Properties", "GetAll",
                                     g_variant_new("(s)", ITEM), "(a{sv})");
    if (!result) { hide(s, r); return; }
    g_autoptr(GVariant) props = g_variant_get_child_value(result, 0);
    const char *status = "", *title = "", *menu = NULL;
    g_variant_lookup(props, "Status", "&s", &status);
    if (!strcmp(status, "Passive")) { hide(s, r); return; }
    g_variant_lookup(props, "Title", "&s", &title);
    if (!*title) g_variant_lookup(props, "Id", "&s", &title);
    if (!*title) title = r->name;
    gboolean menu_only = FALSE;
    g_variant_lookup(props, "ItemIsMenu", "b", &menu_only);
    g_variant_lookup(props, "Menu", "&o", &menu);
    if (g_strcmp0(r->menu, menu)) {
        g_free(r->menu);
        r->menu = g_strdup(menu);
    }

    VmiaTrayItem item = {.id = r->id, .revision = r->revision, .flags = menu_only ? VMIA_TRAY_MENU_ONLY : 0};
    g_strlcpy(item.title, title, sizeof(item.title));
    const char *end = NULL;
    if (!g_utf8_validate(item.title, -1, &end)) item.title[end - item.title] = '\0';
    if (!strcmp(status, "NeedsAttention")) read_icon(&item, props, "AttentionIconPixmap");
    if (!item.width) read_icon(&item, props, "IconPixmap");
    if (r->menu && strcmp(r->menu, "/")) {
        const char *fields[] = {"label", "enabled", "visible", "type", "toggle-state", "children-display", NULL};
        g_autoptr(GVariant) layout = call(s, r->owner, r->menu, MENU, "GetLayout",
            g_variant_new("(ii^as)", 0, 7, fields), "(u(ia{sv}av))");
        if (layout) {
            g_autoptr(GVariant) root = g_variant_get_child_value(layout, 1);
            append_rows(&item, root, -1, 0);
        }
    }
    const VmiaTrayItem *previous = vmia_tray_find(&s->model, item.id);
    if (previous && !memcmp(previous, &item, sizeof(item))) return;
    item.revision = ++r->revision;
    if (vmia_tray_update(&s->model, &item)) publish(s, VMIA_TRAY_UPDATE, &item, sizeof(item));
}

static gboolean refresh_pending(gpointer data) {
    Session *s = data;
    s->refresh = 0;
    for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i) {
        Registration *r = &s->registrations[i];
        if (r->id && r->dirty) {
            r->dirty = FALSE;
            refresh_item(s, r);
        }
    }
    return G_SOURCE_REMOVE;
}

static void mark_dirty(Session *s, Registration *r) {
    r->dirty = TRUE;
    if (!s->refresh) s->refresh = g_idle_add(refresh_pending, s);
}

static void registration_signal(Session *s, Registration *r, const char *signal) {
    g_autofree char *address = g_strconcat(r->name, r->path, NULL);
    g_dbus_connection_emit_signal(s->bus, NULL, WATCHER_PATH, WATCHER, signal,
                                   g_variant_new("(s)", address), NULL);
}

static void clear_registration(Registration *r) {
    g_free(r->name);
    g_free(r->owner);
    g_free(r->path);
    g_free(r->menu);
    *r = (Registration){0};
}

static void on_signal(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                      const char *signal, GVariant *args, gpointer data) {
    (void)bus;
    Session *s = data;
    if (!strcmp(interface, DBUS) && !strcmp(signal, "NameOwnerChanged")) {
        const char *name, *old, *owner;
        g_variant_get(args, "(&s&s&s)", &name, &old, &owner);
        for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i) {
            Registration *r = &s->registrations[i];
            if (r->id && (!strcmp(name, r->name) || !strcmp(name, r->owner)) &&
                !strcmp(old, r->owner) && strcmp(owner, r->owner)) {
                hide(s, r);
                registration_signal(s, r, "StatusNotifierItemUnregistered");
                clear_registration(r);
            }
        }
        return;
    }
    for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i) {
        Registration *r = &s->registrations[i];
        if (r->id && !g_strcmp0(sender, r->owner) &&
            (!g_strcmp0(path, r->path) || !g_strcmp0(path, r->menu))) mark_dirty(s, r);
    }
}

static void register_item(GDBusConnection *bus, const char *sender, const char *path, const char *interface,
                          const char *method, GVariant *args, GDBusMethodInvocation *reply, gpointer data) {
    (void)bus; (void)path; (void)interface; (void)method;
    Session *s = data;
    const char *address;
    g_variant_get(args, "(&s)", &address);
    gboolean object_path = g_variant_is_object_path(address);
    const char *name = object_path ? sender : address;
    path = object_path ? address : "/StatusNotifierItem";
    g_autoptr(GVariant) query = g_dbus_is_name(name) ?
        call(s, DBUS, "/org/freedesktop/DBus", DBUS, "GetNameOwner", g_variant_new("(s)", name), "(s)") : NULL;
    const char *owner = NULL;
    if (query) g_variant_get(query, "(&s)", &owner);
    if (!owner || strcmp(owner, sender)) {
        g_dbus_method_invocation_return_error_literal(reply, G_DBUS_ERROR, G_DBUS_ERROR_INVALID_ARGS,
                                                       "Tray item must be owned by its caller");
        return;
    }
    Registration *slot = NULL;
    for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i) {
        Registration *r = &s->registrations[i];
        if (r->id && !strcmp(r->owner, owner) && !strcmp(r->path, path)) {
            g_dbus_method_invocation_return_value(reply, NULL);
            mark_dirty(s, r);
            return;
        }
        if (!r->id && !slot) slot = r;
    }
    if (!slot) {
        g_dbus_method_invocation_return_error_literal(reply, G_DBUS_ERROR, G_DBUS_ERROR_LIMITS_EXCEEDED,
                                                       "Tray item limit reached");
        return;
    }
    *slot = (Registration){.name = g_strdup(name), .owner = g_strdup(owner), .path = g_strdup(path),
                            .id = ++s->next_id};
    g_dbus_method_invocation_return_value(reply, NULL);
    registration_signal(s, slot, "StatusNotifierItemRegistered");
    mark_dirty(s, slot);
}

static GVariant *watcher_property(GDBusConnection *bus, const char *sender, const char *path,
                                  const char *interface, const char *name, GError **error, gpointer data) {
    (void)bus; (void)sender; (void)path; (void)interface; (void)error;
    Session *s = data;
    if (!strcmp(name, "ProtocolVersion")) return g_variant_new_int32(0);
    if (!strcmp(name, "IsStatusNotifierHostRegistered")) return g_variant_new_boolean(s->socket >= 0);
    GVariantBuilder list;
    g_variant_builder_init(&list, G_VARIANT_TYPE("as"));
    for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i) {
        Registration *r = &s->registrations[i];
        if (r->id) {
            g_autofree char *address = g_strconcat(r->name, r->path, NULL);
            g_variant_builder_add(&list, "s", address);
        }
    }
    return g_variant_builder_end(&list);
}

static void handle_action(Session *s) {
    VmiaTrayOpcode op = s->request.header.opcode;
    VmiaTrayAction action = s->request.action;
    if (!vmia_tray_action(&s->model, op, action)) return;
    for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i) {
        Registration *r = &s->registrations[i];
        if (r->id != action.id) continue;
        if (op == VMIA_TRAY_ACTIVATE) {
            g_dbus_connection_call(s->bus, r->owner, r->path, ITEM, "Activate", g_variant_new("(ii)", 0, 0),
                                   NULL, G_DBUS_CALL_FLAGS_NO_AUTO_START, 400, NULL, NULL, NULL);
        } else if (r->menu && op == VMIA_TRAY_MENU_OPEN) {
            g_autoptr(GVariant) changed = call(s, r->owner, r->menu, MENU, "AboutToShow",
                                               g_variant_new("(i)", 0), "(b)");
            gboolean need_update;
            if (changed) {
                g_variant_get(changed, "(b)", &need_update);
                if (need_update) mark_dirty(s, r);
            }
        } else if (r->menu) {
            g_dbus_connection_call(s->bus, r->owner, r->menu, MENU, "Event",
                g_variant_new("(isvu)", action.menu_id, "clicked", g_variant_new_int32(0),
                              (uint32_t)(g_get_monotonic_time() / 1000)), NULL,
                G_DBUS_CALL_FLAGS_NO_AUTO_START, 400, NULL, NULL, NULL);
        }
        break;
    }
}

static gboolean host_ready(gint fd, GIOCondition condition, gpointer data) {
    Session *s = data;
    if (condition & G_IO_IN) {
        ssize_t n = recv(fd, (uint8_t *)&s->request + s->received, sizeof(s->request) - s->received, MSG_DONTWAIT);
        if (n < 0 && (errno == EINTR || errno == EAGAIN)) return G_SOURCE_CONTINUE;
        if (n > 0) {
            s->received += (size_t)n;
            if (s->received != sizeof(s->request)) return G_SOURCE_CONTINUE;
            s->received = 0;
            if (s->request.header.magic == VMIA_TRAY_MAGIC && s->request.header.size == sizeof(VmiaTrayAction)) {
                handle_action(s);
                return G_SOURCE_CONTINUE;
            }
        }
    }
    s->input = 0;
    disconnect_host(s);
    return G_SOURCE_REMOVE;
}

static void app_finished(GPid pid, gint status, gpointer data) {
    Session *s = data;
    g_spawn_close_pid(pid);
    s->status = WIFEXITED(status) ? WEXITSTATUS(status) : WIFSIGNALED(status) ? 128 + WTERMSIG(status) : 125;
    g_main_loop_quit(s->loop);
}

int main(int argc, char **argv) {
    if (argc < 2) return 125;
    signal(SIGPIPE, SIG_IGN);
    Session *s = g_new0(Session, 1);
    s->socket = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    struct sockaddr_un address = {.sun_family = AF_UNIX, .sun_path = HOST_SOCKET};
    if (s->socket >= 0 && connect(s->socket, (struct sockaddr *)&address, sizeof(address))) disconnect_host(s);
    if (s->socket < 0) {
        execvp(argv[1], argv + 1);
        perror(argv[1]);
        return 127;
    }
    struct timeval timeout = {.tv_sec = 1};
    setsockopt(s->socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
    g_autoptr(GError) error = NULL;
    g_autoptr(GDBusConnection) bus = g_bus_get_sync(G_BUS_TYPE_SESSION, NULL, &error);
    if (!bus) {
        fprintf(stderr, "vmia-tray: %s\n", error->message);
        return 125;
    }
    s->bus = bus;
    s->loop = g_main_loop_new(NULL, FALSE);
    g_autoptr(GDBusNodeInfo) info = g_dbus_node_info_new_for_xml(watcher_xml, NULL);
    static const GDBusInterfaceVTable watcher = {.method_call = register_item, .get_property = watcher_property};
    guint watcher_id = g_dbus_connection_register_object(bus, WATCHER_PATH, info->interfaces[0],
                                                          &watcher, s, NULL, &error);
    g_autoptr(GVariant) name = watcher_id ? call(s, DBUS, "/org/freedesktop/DBus", DBUS, "RequestName",
                                                  g_variant_new("(su)", WATCHER, 4u), "(u)") : NULL;
    uint32_t requested = 0;
    if (name) g_variant_get(name, "(u)", &requested);
    if (requested != 1) {
        fprintf(stderr, "vmia-tray: cannot register the tray watcher\n");
        return 125;
    }
    guint subscriptions[] = {
        g_dbus_connection_signal_subscribe(bus, DBUS, DBUS, "NameOwnerChanged",
            "/org/freedesktop/DBus", NULL, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, s, NULL),
        g_dbus_connection_signal_subscribe(bus, NULL, ITEM, NULL, NULL, NULL,
            G_DBUS_SIGNAL_FLAGS_NONE, on_signal, s, NULL),
        g_dbus_connection_signal_subscribe(bus, NULL, MENU, NULL, NULL, NULL,
            G_DBUS_SIGNAL_FLAGS_NONE, on_signal, s, NULL),
        g_dbus_connection_signal_subscribe(bus, NULL, "org.freedesktop.DBus.Properties", "PropertiesChanged",
            NULL, ITEM, G_DBUS_SIGNAL_FLAGS_NONE, on_signal, s, NULL),
    };
    s->input = g_unix_fd_add(s->socket, G_IO_IN | G_IO_ERR | G_IO_HUP, host_ready, s);
    GPid child;
    if (!g_spawn_async(NULL, argv + 1, NULL,
                       G_SPAWN_DO_NOT_REAP_CHILD | G_SPAWN_CHILD_INHERITS_STDIN | G_SPAWN_SEARCH_PATH,
                       NULL, NULL, &child, &error)) {
        fprintf(stderr, "vmia-tray: %s\n", error->message);
        return 127;
    }
    g_child_watch_add(child, app_finished, s);
    g_main_loop_run(s->loop);
    for (size_t i = 0; i < G_N_ELEMENTS(subscriptions); ++i) g_dbus_connection_signal_unsubscribe(bus, subscriptions[i]);
    g_dbus_connection_unregister_object(bus, watcher_id);
    if (s->refresh) g_source_remove(s->refresh);
    for (size_t i = 0; i < VMIA_TRAY_ITEMS; ++i) clear_registration(&s->registrations[i]);
    disconnect_host(s);
    g_main_loop_unref(s->loop);
    int status = s->status;
    g_free(s);
    return status;
}
