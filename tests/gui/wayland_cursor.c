/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_cursor.c -o /tmp/wayland-cursor */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    unsigned calls;
    uint32_t window;
    HostPointerCursor cursor;
    uint8_t pixels[6 * 4 * 4];
} TestCursor;

static void record_cursor(void *ctx, uint32_t window, HostPointerCursor cursor) {
    TestCursor *record = ctx;
    record->calls++;
    record->window = window;
    record->cursor = cursor;
    if (cursor.kind == HOST_CURSOR_BITMAP) {
        size_t length = (size_t)cursor.width * cursor.height * 4;
        assert(length <= sizeof(record->pixels));
        memcpy(record->pixels, cursor.pixels, length);
        record->cursor.pixels = record->pixels;
    }
}

static WlSurface *add_surface(WlClient *client, uint32_t id, uint32_t window) {
    WlSurface *surface = calloc(1, sizeof(*surface));
    assert(surface);
    *surface = (WlSurface){.obj_id = id, .win_id = window, .has_window = window != 0,
                           .buffer_scale = 1, .pointer_extent = {0, 0, 300, 200}};
    assert(obj_add(client, id, OBJ_SURFACE, 4, surface));
    return surface;
}

static WlClient *add_client(WaylandCompositor *comp, size_t index, uint32_t window, int *peer) {
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    WlClient *client = calloc(1, sizeof(*client));
    assert(client);
    client->comp = comp;
    client->fd = sockets[0];
    client->pointer_ids[0] = 2;
    client->pointer_count = 1;
    assert(obj_add(client, 2, OBJ_POINTER, 5, NULL));
    add_surface(client, 3, window);
    add_surface(client, 4, 0);
    add_surface(client, 5, 0);
    *peer = sockets[1];
    comp->clients[index] = client;
    return client;
}

static void choose_cursor(WlClient *client, uint32_t serial, uint32_t surface, uint32_t x, uint32_t y) {
    const uint32_t args[] = {serial, surface, x, y};
    handle_request(client, 2, 0, (const uint8_t *)args, sizeof(args));
}

static void attach_cursor(WlClient *client, uint32_t buffer, int32_t x, int32_t y) {
    const uint32_t args[] = {buffer, (uint32_t)x, (uint32_t)y};
    handle_request(client, 4, 1, (const uint8_t *)args, sizeof(args));
    handle_request(client, 4, 6, NULL, 0);
}

int main(void) {
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    assert(comp);
    TestCursor record = {0};
    comp->hal = (HostDisplayHal){.ctx = &record, .win_set_cursor = record_cursor};
    int first_peer, second_peer;
    WlClient *first = add_client(comp, 0, 41, &first_peer);
    WlClient *second = add_client(comp, 1, 42, &second_peer);
    WlSurface *surface = find_surface(first, 4);

    HostEvent move = {.kind = EV_POINTER_MOTION, .win_id = 41, .x = 20, .y = 30};
    dispatch_host_event(comp, &move);
    assert(record.calls == 1 && record.window == 41 && record.cursor.kind == HOST_CURSOR_DEFAULT);
    uint32_t enter = first->pointer_enter_serial;
    choose_cursor(first, enter - 1, 5, 0, 0);
    assert(!find_surface(first, 5)->is_cursor && record.calls == 1);
    choose_cursor(first, enter, 4, 4, 2);
    assert(surface->is_cursor && record.calls == 2 && record.cursor.kind == HOST_CURSOR_HIDDEN);

    WlShmPool *pool = calloc(1, sizeof(*pool));
    WlBuffer *buffer = calloc(1, sizeof(*buffer));
    assert(pool && buffer);
    FILE *shm = tmpfile();
    assert(shm);
    *pool = (WlShmPool){.fd = dup(fileno(shm)), .refcount = 1};
    fclose(shm);
    uint8_t pixels[4 * 32] = {[0] = 19, [32] = 23};
    assert(pool->fd >= 0 && pwrite(pool->fd, pixels, sizeof(pixels), 0) == sizeof(pixels));
    pool->mapping = shm_mapping_create(pool->fd, sizeof(pixels));
    assert(pool->mapping);
    *buffer = (WlBuffer){.pool = pool, .width = 6, .height = 4, .stride = 32, .obj_id = 6};
    assert(obj_add(first, 6, OBJ_BUFFER, 1, buffer));
    const uint32_t scale = 2, callback = 7;
    handle_request(first, 4, 8, (const uint8_t *)&scale, sizeof(scale));
    handle_request(first, 4, 3, (const uint8_t *)&callback, sizeof(callback));
    flush_due_surface_events(comp);
    assert(obj_find(first, callback));
    attach_cursor(first, 6, 2, -1);
    assert(record.calls == 3 && record.cursor.kind == HOST_CURSOR_BITMAP && record.cursor.has_alpha);
    assert(record.cursor.width == 6 && record.cursor.height == 4);
    assert(record.cursor.logical_width == 3 && record.cursor.logical_height == 2);
    assert(record.cursor.hotspot_x == 2 && record.cursor.hotspot_y == 3);
    assert(record.pixels[0] == 19 && record.pixels[24] == 23);
    flush_due_surface_events(comp);
    assert(!obj_find(first, callback));

    pixels[24] = 31; // Changing the source row padding leaves the presented bitmap unchanged.
    assert(pwrite(pool->fd, &pixels[24], 1, 24) == 1);
    attach_cursor(first, 6, 0, 0);
    assert(record.calls == 3);
    pixels[0] = 29;
    assert(pwrite(pool->fd, pixels, 1, 0) == 1);
    choose_cursor(first, enter, 4, 3, 1);
    assert(record.pixels[0] == 19 && record.cursor.hotspot_x == 3);
    attach_cursor(first, 6, 0, 0);
    assert(record.pixels[0] == 29 && record.calls == 5);

    choose_cursor(first, enter, 0, 0, 0);
    assert(record.cursor.kind == HOST_CURSOR_HIDDEN);
    choose_cursor(first, enter, 4, 1, 1);
    assert(record.cursor.kind == HOST_CURSOR_BITMAP && record.cursor.hotspot_x == 1);
    attach_cursor(first, 0, 0, 0);
    assert(record.cursor.kind == HOST_CURSOR_HIDDEN);
    attach_cursor(first, 6, 0, 0);
    assert(record.cursor.kind == HOST_CURSOR_BITMAP);

    HostEvent button = {.kind = EV_POINTER_BUTTON, .win_id = 41, .u1 = DISPLAY_BTN_LEFT, .u2 = 1};
    dispatch_host_event(comp, &button);
    move.win_id = 42;
    dispatch_host_event(comp, &move);
    assert(comp->pointer_client == first && record.window == 41 && record.cursor.kind == HOST_CURSOR_BITMAP);
    button.u2 = 0;
    dispatch_host_event(comp, &button);
    dispatch_host_event(comp, &move);
    assert(comp->pointer_client == second && record.window == 42 && record.cursor.kind == HOST_CURSOR_DEFAULT);
    unsigned calls = record.calls;
    choose_cursor(first, enter, 4, 5, 5);
    assert(record.calls == calls);
    move.win_id = 41;
    dispatch_host_event(comp, &move);
    assert(first->pointer_enter_serial != enter && record.window == 41);
    choose_cursor(first, enter, 4, 2, 1);
    assert(record.cursor.kind == HOST_CURSOR_DEFAULT);
    choose_cursor(first, first->pointer_enter_serial, 4, 2, 1);
    assert(record.cursor.kind == HOST_CURSOR_BITMAP && record.cursor.hotspot_x == 2 && record.pixels[0] == 29);
    const uint32_t fractional_scale = 4;
    handle_request(first, 4, 8, (const uint8_t *)&fractional_scale, sizeof(fractional_scale));
    handle_request(first, 4, 6, NULL, 0);
    assert(record.cursor.logical_width == 1.5 && record.cursor.logical_height == 1);

    WlSurface *precommitted = find_surface(first, 5);
    const uint32_t attach[] = {6, 0, 0};
    const uint32_t precommitted_callback = 8;
    calls = record.calls;
    uint32_t last_window = comp->next_win_id;
    handle_request(first, 5, 1, (const uint8_t *)attach, sizeof(attach));
    handle_request(first, 5, 3, (const uint8_t *)&precommitted_callback, sizeof(precommitted_callback));
    handle_request(first, 5, 6, NULL, 0);
    flush_due_surface_events(comp);
    assert(!precommitted->has_window && !precommitted->is_cursor && comp->next_win_id == last_window);
    assert(!precommitted->has_pending_buffer && obj_find(first, precommitted_callback));
    assert(record.calls == calls);
    pixels[0] = 43;
    choose_cursor(first, first->pointer_enter_serial, 5, 3, 2);
    assert(precommitted->is_cursor && record.calls == calls + 1);
    assert(record.cursor.kind == HOST_CURSOR_BITMAP && record.pixels[0] == 29);
    assert(record.cursor.hotspot_x == 3 && record.cursor.hotspot_y == 2);
    flush_due_surface_events(comp);
    assert(!obj_find(first, precommitted_callback));

    move.kind = EV_POINTER_LEAVE;
    dispatch_host_event(comp, &move);
    assert(!comp->pointer_client && record.cursor.kind == HOST_CURSOR_DEFAULT);

    client_destroy(first);
    client_destroy(second);
    close(first_peer);
    close(second_peer);
    free(comp);
    puts("Wayland cursor serials, bitmap ownership, scale, hotspots, hiding and focus passed");
}
