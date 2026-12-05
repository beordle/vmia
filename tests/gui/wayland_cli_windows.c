#include "../../runtime/display/wayland.c"

#include <assert.h>

typedef struct {
    int creates, presents, resizes;
    int32_t width, height;
    const void *pixels;
} TestDisplay;

static int create_window(void *ctx, uint32_t id, int32_t width, int32_t height,
                         const char *title, int borderless) {
    TestDisplay *display = ctx;
    assert(id == 1 && width == 160 && height == 233);
    assert(strcmp(title, "WineMine") == 0 && borderless);
    display->creates++;
    return 0;
}

static void resize_window(void *ctx, uint32_t id, int32_t width, int32_t height) {
    TestDisplay *display = ctx;
    assert(id == 1 && width == 144 && height == 200);
    display->resizes++;
}

static void present(void *ctx, uint32_t id, const void *pixels, int32_t width,
                    int32_t height, int32_t stride, int32_t scale, int alpha) {
    TestDisplay *display = ctx;
    assert(id == 1 && stride == 1024 && scale == 1 && !alpha);
    assert(width == display->width && height == display->height && pixels == display->pixels);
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

int main(void) {
    WlClient *client = calloc(1, sizeof(*client));
    uint8_t *storage = calloc(256, 1024);
    assert(client && storage);
    TestDisplay display = {.width = 160, .height = 233, .pixels = storage + 2 * 1024 + 4};
    WaylandCompositor comp = {.hal = {.ctx = &display, .win_create = create_window,
        .win_present_argb = present, .win_set_content_size = resize_window}};
    client->comp = &comp;
    WlShmPool pool = {.mapped = storage, .size = 256 * 1024};
    WlBuffer buffer = {.pool = &pool, .width = 256, .height = 256, .stride = 1024, .format = 1};
    WlSurface app = {.obj_id = 2, .xdg_toplevel_id = 3, .is_xdg = 1, .xdg_configured = 1};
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
    handle_request(client, 4, 2, (const uint8_t *)destination, sizeof(destination));
    handle_request(client, 4, 1, (const uint8_t *)source, sizeof(source));
    attach_and_commit(client, 2);
    attach_and_commit(client, 6);
    assert(display.creates == 1 && display.presents == 1 && display.resizes == 0);

    const int32_t new_destination[] = {144, 200};
    handle_request(client, 4, 2, (const uint8_t *)new_destination, sizeof(new_destination));
    attach_and_commit(client, 2);
    assert(display.creates == 1 && display.presents == 2 && display.resizes == 1);

    free(storage);
    free(client);
    puts("Wayland Wine window title, viewport, resize and cursor verified");
    return 0;
}
