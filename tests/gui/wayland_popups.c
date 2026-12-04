/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_popups.c -o /tmp/wayland-popups */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    uint32_t parent, window;
    HostSurfaceRect geometry;
    int placements, destroys, accepts_input;
} TestDisplay;

static HostSurfaceRect work_area(void *ctx, uint32_t parent_id) {
    (void)ctx;
    assert(parent_id);
    return (HostSurfaceRect){.width = 250, .height = 200};
}

static int create_window(void *ctx, uint32_t win_id, const char *title, HostWindowKind kind,
                         HostSurfaceRect surface, HostSurfaceRect geometry, HostWindowSizeLimits limits,
                         int client_close, HostWindowRelation relation) {
    (void)ctx;
    (void)win_id;
    (void)title;
    (void)surface;
    (void)geometry;
    (void)limits;
    assert(!relation.parent_id && !relation.modal);
    assert(client_close == (kind != HOST_WINDOW_POPUP));
    return 0;
}

static void place_popup(void *ctx, uint32_t win_id, uint32_t parent_id,
                        HostSurfaceRect geometry, int grabbed, int accepts_input) {
    TestDisplay *display = ctx;
    assert(grabbed);
    display->window = win_id;
    display->parent = parent_id;
    display->geometry = geometry;
    display->accepts_input = accepts_input;
    display->placements++;
}

static void destroy_window(void *ctx, uint32_t win_id) {
    TestDisplay *display = ctx;
    assert(win_id);
    display->destroys++;
}

static WlSurface *create_surface(WlClient *client, uint32_t id, uint32_t xdg) {
    WlSurface *surface = calloc(1, sizeof(*surface));
    assert(surface);
    surface->obj_id = id;
    assert(obj_add(client, id, OBJ_SURFACE, 4, surface));
    uint32_t args[] = {xdg, id};
    handle_request(client, 2, 2, (const uint8_t *)args, sizeof(args));
    return surface;
}

#define REQUEST(client, id, opcode, ...) do { \
    const uint32_t args[] = {__VA_ARGS__}; \
    handle_request(client, id, opcode, (const uint8_t *)args, sizeof(args)); \
} while (0)

static void release_object(WlClient *client, uint32_t id) {
    const uint8_t empty = 0;
    handle_request(client, id, 0, &empty, 0);
}

static uint32_t expect_event(WlClient *client, size_t *offset, uint32_t id, uint32_t opcode) {
    uint32_t header[2];
    assert(*offset + sizeof(header) <= client->out_len);
    memcpy(header, client->out_buf + *offset, sizeof(header));
    uint32_t size = header[1] >> 16;
    assert(header[0] == id && (header[1] & 0xffff) == opcode);
    assert(size >= sizeof(header) && *offset + size <= client->out_len);
    uint32_t value = 0;
    if (size >= sizeof(header) + sizeof(value))
        memcpy(&value, client->out_buf + *offset + sizeof(header), sizeof(value));
    *offset += size;
    return value;
}

static void attach_pixels(WlClient *client, WlSurface *surface, uint32_t buffer) {
    REQUEST(client, surface->obj_id, 1, buffer, 0, 0);
    surface_commit(client, surface);
}

int main(void) {
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    assert(comp && client);
    TestDisplay display = {0};
    comp->hal = (HostDisplayHal){
        .ctx = &display,
        .win_create = create_window,
        .win_destroy = destroy_window,
        .win_place_popup = place_popup,
        .win_popup_work_area = work_area,
    };
    comp->clients[0] = client;
    client->comp = comp;
    client->fd = sockets[0];
    assert(obj_add(client, 2, OBJ_XDG_WM_BASE, 3, NULL));
    assert(obj_add(client, 3, OBJ_SEAT, 5, NULL));

    uint8_t pixels[100 * 90 * 4] = {0};
    WlShmMapping mapping = {.mapped = pixels, .size = sizeof(pixels)};
    WlShmPool pool = {.mapping = &mapping};
    WlBuffer buffer = {.pool = &pool, .width = 100, .height = 90, .stride = 400, .obj_id = 4};
    assert(obj_add(client, 4, OBJ_BUFFER, 1, &buffer));

    WlSurface *parent = create_surface(client, 5, 6);
    REQUEST(client, 6, 1, 7);  // xdg_surface.get_toplevel
    surface_commit(client, parent);
    REQUEST(client, 6, 4, comp->next_serial);
    attach_pixels(client, parent, 4);
    assert(parent->has_window && parent->xdg_configured);

    REQUEST(client, 2, 1, 8); // create_positioner
    REQUEST(client, 8, 1, 100, 90);
    REQUEST(client, 8, 2, 240, 180, 1, 1);
    REQUEST(client, 8, 3, 8); // bottom right anchor and gravity
    REQUEST(client, 8, 4, 8);
    REQUEST(client, 8, 5, 12); // flip both axes
    WlSurface *popup = create_surface(client, 9, 10);
    REQUEST(client, 10, 2, 11, 6, 8);
    remember_input_serial(client, parent, 55);
    REQUEST(client, 11, 1, 3, 55);
    release_object(client, 8); // get_popup copies the positioner rules
    client->out_len = 0;
    surface_commit(client, popup);

    size_t offset = 0;
    assert(expect_event(client, &offset, 11, 0) == 140);
    uint32_t serial = expect_event(client, &offset, 10, 0);
    assert(offset == client->out_len && !popup->has_window);
    REQUEST(client, 10, 4, serial);
    attach_pixels(client, popup, 4);
    assert(display.placements == 1 && display.parent == parent->win_id);
    assert(display.window == popup->win_id && display.geometry.x == 140 && display.geometry.y == 90);

    REQUEST(client, 2, 1, 8);
    REQUEST(client, 8, 1, 100, 90);
    REQUEST(client, 8, 2, 200, 180, 1, 1);
    REQUEST(client, 8, 3, 8);
    REQUEST(client, 8, 4, 8);
    REQUEST(client, 8, 5, 33); // slide horizontally, resize vertically
    client->out_len = 0;
    REQUEST(client, 11, 2, 8, 123); // xdg_popup.reposition
    offset = 0;
    assert(expect_event(client, &offset, 11, 2) == 123);
    assert(expect_event(client, &offset, 11, 0) == 150);
    serial = expect_event(client, &offset, 10, 0);
    assert(offset == client->out_len && display.placements == 1);
    surface_commit(client, popup);
    REQUEST(client, 10, 4, serial);
    assert(display.placements == 1);
    surface_commit(client, popup);
    assert(display.placements == 2);
    assert(display.geometry.x == 150 && display.geometry.y == 181 && display.geometry.height == 19);

    WlSurface *nested = create_surface(client, 12, 13);
    REQUEST(client, 13, 2, 14, 10, 8);
    REQUEST(client, 14, 1, 3, 55); // Nested GTK menus can use the original grab serial.
    surface_commit(client, nested);
    REQUEST(client, 13, 4, comp->next_serial);
    attach_pixels(client, nested, 4);
    assert(display.placements == 3 && display.parent == popup->win_id);
    assert(display.accepts_input);
    nested->pending_input_region = calloc(1, sizeof(WlRegion));
    assert(nested->pending_input_region);
    nested->input_region_pending = 1;
    surface_commit(client, nested);
    assert(display.placements == 4 && !display.accepts_input);

    client->out_len = 0;
    uint32_t old_window = parent->win_id;
    attach_pixels(client, parent, 0); // Hide the toplevel while both popups are mapped.
    offset = 0;
    expect_event(client, &offset, 14, 1);
    expect_event(client, &offset, 11, 1);
    assert(offset == client->out_len && display.destroys == 3);
    assert(!popup->has_window && !nested->has_window && !parent->has_window && !parent->xdg_configured);
    surface_commit(client, parent);
    REQUEST(client, 6, 4, comp->next_serial);
    attach_pixels(client, parent, 4);
    assert(parent->has_window && parent->win_id != old_window);

    assert(!client->dead);
    obj_find(client, 4)->data = NULL;
    client_destroy(client);
    close(sockets[1]);
    free(comp);
    puts("Wayland popup placement, reposition, nested dismissal and toplevel remap passed");
}
