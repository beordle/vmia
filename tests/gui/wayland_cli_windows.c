#include "../../runtime/display/wayland.c"

#include <assert.h>

typedef struct {
    int creates, presents, resizes, sizing_updates, resize_gestures;
    int maximize_requests, maximize_requested, minimize_requests;
    int destroys, moves;
    int32_t width, height;
    const void *pixels;
    HostPopupPlacement popup;
    HostWindowPolicy sizing;
} TestDisplay;

static int create_window(void *ctx, uint32_t id, int32_t width, int32_t height,
                         const char *title, int borderless, HostPopupPlacement popup, HostWindowPolicy sizing) {
    TestDisplay *display = ctx;
    assert(borderless);
    assert(!sizing.native_resize);
    if (id == 1) {
        assert(width == 160 && height == 233);
        assert(strcmp(title, "WineMine") == 0 && !popup.parent_id);
    } else {
        assert(width == 137 && height == 178 && popup.parent_id == 1);
        display->popup = popup;
    }
    display->creates++;
    return 0;
}

static void resize_window(void *ctx, uint32_t id, int32_t width, int32_t height) {
    TestDisplay *display = ctx;
    assert(id == 1 && width == 144 && height == 200);
    display->resizes++;
}

static void set_window_sizing(void *ctx, uint32_t id, HostWindowPolicy sizing) {
    TestDisplay *display = ctx;
    assert(id == 1 && !sizing.native_resize);
    display->sizing = sizing;
    display->sizing_updates++;
}

static void maximize_window(void *ctx, uint32_t id, int maximized) {
    TestDisplay *display = ctx;
    assert(id == 1);
    display->maximize_requests++;
    display->maximize_requested = maximized;
}

static void minimize_window(void *ctx, uint32_t id) {
    TestDisplay *display = ctx;
    assert(id == 1);
    display->minimize_requests++;
}

static void destroy_window(void *ctx, uint32_t id) {
    TestDisplay *display = ctx;
    assert(id > 1);
    display->destroys++;
}

static void move_child_window(void *ctx, uint32_t id, int32_t x, int32_t y) {
    TestDisplay *display = ctx;
    assert(id > 1 && x == 9 && y == 51);
    display->moves++;
}

static void begin_resize(void *ctx, uint32_t id, uint32_t edges) {
    TestDisplay *display = ctx;
    assert(id == 1 && edges == DISPLAY_EDGE_RIGHT);
    display->resize_gestures++;
}

static void present(void *ctx, uint32_t id, const void *pixels, int32_t width,
                    int32_t height, int32_t stride, int32_t scale, int alpha) {
    TestDisplay *display = ctx;
    assert(stride == 1024 && scale == 1 && !alpha);
    if (id == 1)
        assert(width == display->width && height == display->height && pixels == display->pixels);
    else
        assert(width == 137 && height == 178);
    display->presents++;
}

static void set_string(WlClient *client, uint32_t id, uint16_t opcode, const char *value) {
    WlMsg message;
    msg_begin(&message, id, opcode);
    msg_str(&message, value);
    handle_request(client, id, opcode, message.data + 8, message.len - 8);
}

static void attach_and_commit(WlClient *client, uint32_t surface) {
    const uint32_t attach[] = {5, 0, 0};
    client->out_len = 0;
    handle_request(client, surface, 1, (const uint8_t *)attach, sizeof(attach));
    handle_request(client, surface, 6, (const uint8_t *)attach, 0);
    const uint32_t release[] = {5, 8u << 16};
    assert(client->out_len == sizeof(release));
    assert(memcmp(client->out_buf, release, sizeof(release)) == 0);
}

static void check_size_limits(WlClient *client, TestDisplay *display) {
    obj_add(client, 9, OBJ_XDG_SURFACE, 2, NULL)->aux_id = 2;
    const int32_t fixed[] = {150, 220};
    const int32_t geometry[] = {4, 5, 150, 220};
    handle_request(client, 3, 7, (const uint8_t *)fixed, sizeof(fixed));
    handle_request(client, 3, 8, (const uint8_t *)fixed, sizeof(fixed));
    handle_request(client, 9, 3, (const uint8_t *)geometry, sizeof(geometry));
    assert(display->sizing_updates == 0);
    handle_request(client, 2, 6, (const uint8_t *)fixed, 0);
    assert(display->sizing_updates == 1 && display->resizes == 0);
    assert(display->sizing.limits.min_width == 160 && display->sizing.limits.max_width == 160);
    assert(display->sizing.limits.min_height == 233 && display->sizing.limits.max_height == 233);

    const int32_t reset[] = {0, 0};
    handle_request(client, 3, 7, (const uint8_t *)reset, sizeof(reset));
    handle_request(client, 2, 6, (const uint8_t *)reset, 0);
    assert(display->sizing_updates == 2 && !display->sizing.limits.max_width);

    client->comp->clients[0] = client;
    client->out_len = 0;
    obj_add(client, 15, OBJ_SEAT, 5, NULL);
    const HostEvent move = {.kind = EV_POINTER_MOTION, .win_id = 1, .x = 159, .y = 100};
    const HostEvent press = {.kind = EV_POINTER_BUTTON, .win_id = 1, .u1 = DISPLAY_BTN_LEFT, .u2 = 1};
    dispatch_host_event(client->comp, &move);
    dispatch_host_event(client->comp, &press);
    uint32_t resize[] = {15, client->resize_press_serial - 1, DISPLAY_EDGE_RIGHT};
    handle_request(client, 3, 6, (const uint8_t *)resize, sizeof(resize));
    assert(display->resize_gestures == 0);
    resize[1]++;
    handle_request(client, 3, 6, (const uint8_t *)resize, sizeof(resize));
    handle_request(client, 3, 6, (const uint8_t *)resize, sizeof(resize));
    assert(display->resize_gestures == 1);
}

static void check_popups(WlClient *client, TestDisplay *display) {
    WaylandCompositor *comp = client->comp;
    WlSurface menu = {.obj_id = 7, .is_xdg = 1, .xdg_configured = 1, .xdg_toplevel_id = 8,
        .vp_source = {0, 0, 137 * 256, 178 * 256}};
    obj_add(client, 7, OBJ_SURFACE, 4, &menu);
    obj_add(client, 8, OBJ_XDG_TOPLEVEL, 2, NULL)->aux_id = 7;
    set_string(client, 8, 2, "");
    set_string(client, 8, 3, "winemine.exe");

    comp->clients[0] = client;
    comp->legacy_wine_popups = 1;
    client->out_len = 0;
    const HostEvent move = {.kind = EV_POINTER_MOTION, .win_id = 1, .x = 6, .y = 36};
    const HostEvent press = {.kind = EV_POINTER_BUTTON, .win_id = 1, .u1 = DISPLAY_BTN_LEFT, .u2 = 1};
    dispatch_host_event(comp, &move);
    dispatch_host_event(comp, &press);

    comp->legacy_wine_popups = 0;
    assert(!legacy_wine_popup(client, &menu, 137, 178).parent_id);
    comp->legacy_wine_popups = 1;
    set_string(client, 8, 2, "Dialog");
    assert(!legacy_wine_popup(client, &menu, 137, 178).parent_id);
    set_string(client, 8, 2, "");
    set_string(client, 8, 3, "different.exe");
    assert(!legacy_wine_popup(client, &menu, 137, 178).parent_id);
    set_string(client, 8, 3, "winemine.exe");
    client->popup_press.time_ms -= 751;
    assert(!legacy_wine_popup(client, &menu, 137, 178).parent_id);
    dispatch_host_event(comp, &press);
    attach_and_commit(client, 7);
    assert(display->popup.x == 6 && display->popup.y == 40 && !client->popup_press.surface_id);

    WlSurface popup = {.obj_id = 10, .is_xdg = 1, .xdg_surface_id = 11,
        .vp_source = {0, 0, 137 * 256, 178 * 256}};
    obj_add(client, 9, OBJ_XDG_SURFACE, 2, NULL)->aux_id = 2;
    obj_add(client, 10, OBJ_SURFACE, 4, &popup);
    obj_add(client, 11, OBJ_XDG_SURFACE, 2, NULL)->aux_id = 10;
    obj_add(client, 12, OBJ_XDG_WM_BASE, 2, NULL);
    const uint32_t create_pos[] = {13};
    const uint32_t size[] = {137, 178};
    const uint32_t rect[] = {4, 30, 20, 15};
    const uint32_t anchor[] = {6}; // bottom-left
    const uint32_t gravity[] = {8}; // bottom-right
    const uint32_t offset[] = {1, 2};
    const uint32_t create_popup[] = {14, 9, 13};
    handle_request(client, 12, 1, (const uint8_t *)create_pos, sizeof(create_pos));
    handle_request(client, 13, 1, (const uint8_t *)size, sizeof(size));
    handle_request(client, 13, 2, (const uint8_t *)rect, sizeof(rect));
    handle_request(client, 13, 3, (const uint8_t *)anchor, sizeof(anchor));
    handle_request(client, 13, 4, (const uint8_t *)gravity, sizeof(gravity));
    handle_request(client, 13, 6, (const uint8_t *)offset, sizeof(offset));
    handle_request(client, 11, 2, (const uint8_t *)create_popup, sizeof(create_popup));
    handle_request(client, 13, 0, (const uint8_t *)create_pos, 0);
    client->out_len = 0;
    handle_request(client, 10, 6, (const uint8_t *)create_pos, 0);
    const uint32_t configure[] = {14, 24u << 16, 5, 47, 137, 178};
    assert(client->out_len == sizeof(configure) + 12);
    assert(!memcmp(client->out_buf, configure, sizeof(configure)));
    attach_and_commit(client, 10);
    assert(display->popup.x == 5 && display->popup.y == 47);
    obj_find(client, popup.obj_id)->data = NULL;
    obj_find(client, menu.obj_id)->data = NULL;
}

static void check_subsurface(WlClient *client, TestDisplay *display) {
    WlSurface child = {.obj_id = 18, .vp_source = {0, 0, 137 * 256, 178 * 256}};
    obj_add(client, 17, OBJ_SUBCOMPOSITOR, 1, NULL);
    obj_add(client, child.obj_id, OBJ_SURFACE, 4, &child);
    const uint32_t role[] = {19, 18, 2};
    const int32_t position[] = {3, 48};
    handle_request(client, 17, 1, (const uint8_t *)role, sizeof(role));
    handle_request(client, 19, 5, NULL, 0);
    handle_request(client, 19, 1, (const uint8_t *)position, sizeof(position));
    assert(child.sub_x == 0 && child.sub_y == 0);
    handle_request(client, 2, 6, NULL, 0);
    attach_and_commit(client, child.obj_id);
    assert(child.has_window && display->popup.x == 3 && display->popup.y == 48);
    WlClient *focused_client = NULL;
    assert(find_surface_by_win(client->comp, child.win_id, &focused_client) == &child && focused_client == client);

    const int32_t moved[] = {9, 51};
    handle_request(client, 19, 1, (const uint8_t *)moved, sizeof(moved));
    assert(display->moves == 0);
    handle_request(client, 2, 6, NULL, 0);
    assert(display->moves == 1);
    handle_request(client, 19, 0, NULL, 0);
    assert(!child.has_window && display->destroys == 1);
    obj_find(client, child.obj_id)->data = NULL;
}

int main(void) {
    WlClient *client = calloc(1, sizeof(*client));
    uint8_t *storage = calloc(256, 1024);
    assert(client && storage);
    TestDisplay display = {.width = 160, .height = 233, .pixels = storage + 2 * 1024 + 4};
    WaylandCompositor comp = {.hal = {.ctx = &display, .win_create = create_window,
        .win_destroy = destroy_window, .win_set_position = move_child_window,
        .win_present_argb = present, .win_set_content_size = resize_window,
        .win_set_policy = set_window_sizing, .win_begin_resize = begin_resize,
        .win_set_maximized = maximize_window, .win_minimize = minimize_window}};
    client->comp = &comp;
    WlShmPool pool = {.mapped = storage, .size = 256 * 1024};
    WlBuffer buffer = {.pool = &pool, .width = 256, .height = 256, .stride = 1024, .format = 1};
    WlSurface app = {.obj_id = 2, .xdg_toplevel_id = 3, .xdg_surface_id = 16, .is_xdg = 1};
    WlSurface cursor = {.obj_id = 6};
    assert(obj_add(client, 2, OBJ_SURFACE, 4, &app));
    obj_add(client, 3, OBJ_XDG_TOPLEVEL, 2, NULL)->aux_id = 2;
    obj_add(client, 4, OBJ_VIEWPORT, 1, NULL)->aux_id = 2;
    assert(obj_add(client, 5, OBJ_BUFFER, 1, &buffer));
    assert(obj_add(client, 6, OBJ_SURFACE, 4, &cursor));

    set_string(client, 3, 2, "WineMine");
    set_string(client, 3, 3, "winemine.exe");
    const int32_t destination[] = {160, 233};
    const int32_t source[] = {1 * 256, 2 * 256, 160 * 256, 233 * 256};
    handle_request(client, 3, 9, (const uint8_t *)destination, 0);
    handle_request(client, 3, 13, (const uint8_t *)destination, 0);
    assert(app.maximized && app.minimize_on_map && !display.maximize_requests && !display.minimize_requests);
    handle_request(client, 2, 6, (const uint8_t *)destination, 0);
    const uint32_t initial_maximized[] = {3, 24u << 16, 0, 0, sizeof(uint32_t), 1};
    assert(client->out_len == sizeof(initial_maximized) + 12);
    assert(!memcmp(client->out_buf, initial_maximized, sizeof(initial_maximized)));
    handle_request(client, 4, 2, (const uint8_t *)destination, sizeof(destination));
    handle_request(client, 4, 1, (const uint8_t *)source, sizeof(source));
    attach_and_commit(client, 2);
    attach_and_commit(client, 6);
    assert(display.creates == 1 && display.presents == 1 && display.resizes == 0);
    assert(display.maximize_requests == 1 && display.maximize_requested && display.minimize_requests == 1);
    assert(!app.minimize_on_map);
    handle_request(client, 3, 10, (const uint8_t *)destination, 0);
    assert(app.maximized && display.maximize_requests == 2 && !display.maximize_requested);
    handle_request(client, 3, 13, (const uint8_t *)destination, 0);
    assert(display.minimize_requests == 2);

    // The compositor changes its state when Cocoa reports the restored geometry.
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    client->fd = sockets[0];
    comp.clients[0] = client;
    client->out_len = 0;
    const HostEvent configure = {.kind = EV_CONFIGURE, .win_id = 1, .w = 160, .h = 233};
    const HostEvent focus = {.kind = EV_FOCUS, .win_id = 1, .u1 = 1};
    dispatch_host_event(&comp, &configure);
    dispatch_host_event(&comp, &focus);
    const int32_t thumbnail[] = {160, 31};
    handle_request(client, 4, 2, (const uint8_t *)thumbnail, sizeof(thumbnail));
    attach_and_commit(client, 2);
    assert(app.minimized && !app.maximized && app.width == 160 && app.height == 233);
    assert(!display.resizes && display.presents == 1);
    client->out_len = 0;
    handle_request(client, 4, 2, (const uint8_t *)destination, sizeof(destination));
    uint32_t reply[16];
    assert(recv(sockets[1], reply, sizeof(reply), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    const HostEvent restore = {.kind = EV_MINIMIZED, .win_id = 1};
    dispatch_host_event(&comp, &restore);
    const uint32_t restored[] = {3, 24u << 16, 160, 233, sizeof(uint32_t), 4};
    assert(recv(sockets[1], reply, sizeof(reply), MSG_DONTWAIT) == sizeof(restored) + 12);
    assert(!memcmp(reply, restored, sizeof(restored)));
    assert(!app.minimized && app.activated);

    check_size_limits(client, &display);
    check_popups(client, &display);
    check_subsurface(client, &display);
    const int32_t new_destination[] = {144, 200};
    handle_request(client, 4, 2, (const uint8_t *)new_destination, sizeof(new_destination));
    app.resizing = 1;
    attach_and_commit(client, 2);
    assert(app.width == 160 && app.height == 233 && display.resizes == 0);

    app.resizing = 0;
    app.resize_serial = 42;
    const uint32_t stale_ack[] = {41};
    handle_request(client, 9, 4, (const uint8_t *)stale_ack, sizeof(stale_ack));
    attach_and_commit(client, 2);
    assert(app.width == 160 && app.height == 233 && display.resizes == 0);

    const uint32_t current_ack[] = {42};
    handle_request(client, 9, 4, (const uint8_t *)current_ack, sizeof(current_ack));
    attach_and_commit(client, 2);
    assert(display.creates == 4 && display.presents == 7 && display.resizes == 1);

    close(sockets[0]);
    close(sockets[1]);
    free(storage);
    free(client);
    puts("Wayland viewport, size limits, guest resize, popups and window states verified");
    return 0;
}
