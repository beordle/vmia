/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_lifecycle.c -o /tmp/wayland-lifecycle */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    HostWindowRelation relations[8];
    uint32_t fullscreen_window;
    int fullscreen, fullscreen_requests;
    int frames;
    HostFrameTiming timing;
} TestDisplay;

static int create_window(void *ctx, uint32_t id, const char *title, HostWindowKind kind,
                         HostSurfaceRect surface, HostSurfaceRect geometry, HostWindowSizeLimits limits,
                         int close, HostWindowRelation relation) {
    (void)title; (void)kind; (void)surface; (void)geometry; (void)limits;
    assert(close && id < 8);
    ((TestDisplay *)ctx)->relations[id] = relation;
    return 0;
}

static void set_parent(void *ctx, uint32_t id, HostWindowRelation relation) {
    assert(id < 8);
    ((TestDisplay *)ctx)->relations[id] = relation;
}

static void set_fullscreen(void *ctx, uint32_t id, int fullscreen, uint32_t output) {
    TestDisplay *display = ctx;
    assert(!output);
    display->fullscreen_window = id;
    display->fullscreen = fullscreen;
    display->fullscreen_requests++;
}

static void present_frame(void *ctx, uint32_t id, const void *pixels, int32_t width, int32_t height,
                          int32_t stride, int32_t scale, HostSurfaceRect surface, HostSurfaceRect geometry,
                          HostWindowKind kind, int alpha, HostFrameTiming timing, const HostSurfaceTree *tree) {
    (void)id; (void)pixels; (void)width; (void)height; (void)stride; (void)scale;
    (void)surface; (void)geometry; (void)kind; (void)alpha; (void)tree;
    TestDisplay *display = ctx;
    display->frames++;
    display->timing = timing;
}

#define REQUEST(client, id, opcode, ...) do { \
    const uint32_t args[] = {__VA_ARGS__}; \
    handle_request(client, id, opcode, (const uint8_t *)args, sizeof(args)); \
} while (0)

static void empty_request(WlClient *client, uint32_t id, uint16_t opcode) {
    const uint8_t empty = 0;
    handle_request(client, id, opcode, &empty, 0);
}

static WlSurface *toplevel(WlClient *client, uint32_t id) {
    WlSurface *surface = calloc(1, sizeof(*surface));
    assert(surface);
    surface->obj_id = id;
    surface->buffer_scale = 1;
    obj_add(client, id, OBJ_SURFACE, 4, surface);
    REQUEST(client, 2, 2, id + 1, id);
    REQUEST(client, id + 1, 1, id + 2);
    return surface;
}

static void attach(WlClient *client, WlSurface *surface, uint32_t id) {
    REQUEST(client, surface->obj_id, 1, id, 0, 0);
    surface_commit(client, surface);
}

static void read_configure(int fd, uint32_t role, int32_t width, int32_t height, uint32_t state) {
    uint32_t event[32];
    assert(recv(fd, event, sizeof(event), 0) == 40);
    assert(event[0] == role && event[1] == (28u << 16));
    assert((int32_t)event[2] == width && (int32_t)event[3] == height);
    assert(event[4] == 8 && event[5] == state && event[6] == 4);
}

static void read_ping(int fd, uint32_t serial) {
    uint32_t event[3];
    assert(recv(fd, event, sizeof(event), 0) == 12);
    assert(event[0] == 2 && event[1] == (12u << 16) && event[2] == serial);
}

static void check_preview_coalescing(void) {
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    assert(comp && client && pthread_mutex_init(&comp->ev_lock, NULL) == 0);
    comp->clients[0] = client;
    comp->next_serial = 30;
    client->comp = comp;
    client->fd = sockets[0];
    obj_add(client, 2, OBJ_XDG_WM_BASE, 3, NULL);
    WlSurface *surface = toplevel(client, 10);
    surface->has_window = surface->xdg_configured = 1;
    surface->win_id = 1;
    surface->width = 700;
    surface->height = 500;
    surface->resize = (WlLiveResize){.sent_width = 700, .sent_height = 500, .serial = 30,
                                   .sent_ms = 100, .active = 1, .phase = RESIZE_WAIT_FRAME};
    live_resize_frame_ready(&surface->resize, 180);

    HostEvent drag = {.kind = EV_CONFIGURE, .win_id = 1, .w = 816, .h = 500, .u2 = 1, .time_ms = 208};
    dispatch_host_event(comp, &drag);
    assert(flush_live_resize(client, surface, 208) == 0);
    client_flush(client);
    uint32_t probe = surface->resize.probe_serial;
    read_ping(sockets[1], probe);
    resize_probe_pong(client, 2, probe, 210);
    assert(flush_live_resize(client, surface, 210) == 30 && client->out_len == 0);

    drag.w = 737;
    drag.time_ms = 236;
    dispatch_host_event(comp, &drag);
    assert(flush_live_resize(client, surface, 236) == 20 && client->out_len == 0);
    drag.w = 659;
    drag.time_ms = 250;
    dispatch_host_event(comp, &drag);
    assert(flush_live_resize(client, surface, 250) == 6 && client->out_len == 0);
    assert(flush_live_resize(client, surface, 256) == 0); // Deadline under continuous motion.
    client_flush(client);
    read_configure(sockets[1], 12, 659, 500, 3);

    live_resize_frame_ready(&surface->resize, 354);
    drag.w = 793;
    drag.time_ms = 389;
    dispatch_host_event(comp, &drag);
    assert(flush_live_resize(client, surface, 389) == 0);
    client_flush(client);
    probe = surface->resize.probe_serial;
    read_ping(sockets[1], probe);
    resize_probe_pong(client, 2, probe, 390);
    assert(flush_live_resize(client, surface, 390) == 31 && client->out_len == 0);
    drag.w = 743;
    drag.time_ms = 400;
    drag.queued_us = 400000;
    drag.u2 = 0;
    dispatch_host_event(comp, &drag);
    uint32_t final[16];
    assert(recv(sockets[1], final, sizeof(final), 0) == 36);
    assert(final[2] == 743 && final[3] == 500 && final[4] == 4 && final[5] == 4);
    assert(!surface->resize.active && flush_live_resize(client, surface, 410) == -1);

    client_destroy(client);
    close(sockets[1]);
    pthread_mutex_destroy(&comp->ev_lock);
    free(comp);
}

int main(void) {
    check_preview_coalescing();
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    assert(comp && client);
    TestDisplay display = {0};
    comp->hal = (HostDisplayHal){
        .ctx = &display, .win_create = create_window, .win_set_parent = set_parent,
        .win_set_fullscreen = set_fullscreen, .win_present_argb = present_frame,
    };
    comp->clients[0] = client;
    client->comp = comp;
    client->fd = sockets[0];
    obj_add(client, 2, OBJ_XDG_WM_BASE, 3, NULL);
    obj_add(client, 3, OBJ_XDG_DIALOG_MGR, 1, NULL);

    uint32_t pixels[80 * 60] = {0};
    WlShmMapping mapping = {.mapped = pixels, .size = sizeof(pixels)};
    WlShmPool pool = {.mapping = &mapping};
    WlBuffer buffer = {.pool = &pool, .width = 80, .height = 60, .stride = 320, .obj_id = 4};
    obj_add(client, 4, OBJ_BUFFER, 1, &buffer);

    WlSurface *root = toplevel(client, 10);
    REQUEST(client, 12, 11, 0); // Request fullscreen before any buffer is mapped.
    surface_commit(client, root);
    assert(root->fullscreen_on_map && !display.fullscreen_requests);
    attach(client, root, 4);
    assert(display.fullscreen_requests == 1 && display.fullscreen && display.fullscreen_window == root->win_id);

    client->out_len = 0;
    root->size_limits = (HostWindowSizeLimits){.max_width = 850, .max_height = 600};
    HostEvent full = {.kind = EV_FULLSCREEN, .win_id = root->win_id, .w = 1512, .h = 949, .u1 = 1, .u2 = 1};
    dispatch_host_event(comp, &full);
    read_configure(sockets[1], 12, 1512, 949, 2);
    assert(root->fullscreen && root->maximized);
    HostEvent screen_resize = {.kind = EV_CONFIGURE, .win_id = root->win_id, .w = 1440, .h = 900};
    dispatch_host_event(comp, &screen_resize);
    read_configure(sockets[1], 12, 1440, 900, 2);
    empty_request(client, 12, 12);
    assert(display.fullscreen_requests == 2 && !display.fullscreen);

    full.w = 700;
    full.h = 500;
    full.u1 = 0;
    dispatch_host_event(comp, &full);
    read_configure(sockets[1], 12, 700, 500, 1);
    assert(!root->fullscreen);

    // Wait for a responsive client, then send its latest geometry.
    HostEvent resize = {.kind = EV_CONFIGURE, .win_id = root->win_id, .w = 720, .h = 500, .u2 = 1, .time_ms = 100};
    dispatch_host_event(comp, &resize);
    assert(flush_live_resize(client, root, 100) == 0);
    client_flush(client);
    uint32_t probe = root->resize.probe_serial;
    read_ping(sockets[1], probe);
    resize.w = 710;
    resize.time_ms = 108;
    dispatch_host_event(comp, &resize);
    assert(flush_live_resize(client, root, 108) == -1);
    resize_probe_pong(client, 2, probe + 1, 149);
    assert(flush_live_resize(client, root, 149) == -1);
    resize_probe_pong(client, 2, probe, 150);
    assert(flush_live_resize(client, root, 165) == 1);
    assert(flush_live_resize(client, root, 166) == 0);
    client_flush(client);
    read_configure(sockets[1], 12, 710, 500, 3);

    REQUEST(client, 11, 4, root->resize.serial);
    surface_commit(client, root); // An ack and a commit without pixels are insufficient.
    assert(flush_live_resize(client, root, 179) == -1);
    resize.w = 730;
    resize.time_ms = 180;
    dispatch_host_event(comp, &resize);
    live_resize_frame_ready(&root->resize, 294);
    assert(flush_live_resize(client, root, 325) == 1);
    assert(flush_live_resize(client, root, 326) == 0);
    client_flush(client);
    read_ping(sockets[1], root->resize.probe_serial);
    resize_probe_pong(client, 2, root->resize.probe_serial, 327);
    assert(flush_live_resize(client, root, 327) == 0);
    client_flush(client);
    read_configure(sockets[1], 12, 730, 500, 3);

    resize.w = 712;
    resize.time_ms = 372;
    dispatch_host_event(comp, &resize);
    assert(flush_live_resize(client, root, 380) == -1);
    // Release sends the final size even while the previous frame is outstanding.
    uint32_t superseded = root->resize.serial;
    resize.u2 = 0;
    resize.time_ms = 381;
    resize.queued_us = 381000;
    dispatch_host_event(comp, &resize);
    uint32_t final_configure[16];
    assert(recv(sockets[1], final_configure, sizeof(final_configure), 0) == 36);
    assert(final_configure[2] == 712 && final_configure[3] == 500 && final_configure[4] == 4 && final_configure[5] == 4);
    assert(!root->resize.active && flush_live_resize(client, root, 381) == -1);

    int frames = display.frames;
    REQUEST(client, 11, 4, superseded);
    attach(client, root, 4);
    client_flush(client);
    uint32_t release[2];
    assert(recv(sockets[1], release, sizeof(release), 0) == 8 && release[0] == 4);
    assert(display.frames == frames && awaiting_final_resize(root));
    REQUEST(client, 11, 4, root->resize_final_serial);
    attach(client, root, 4);
    assert(display.frames == frames + 1 && display.timing.resize_finished_us == resize.queued_us);

    resize.u2 = 1;
    resize.w = 748;
    dispatch_host_event(comp, &resize);
    assert(flush_live_resize(client, root, 410) == 0);
    probe = root->resize.probe_serial;
    resize.u2 = 0;
    dispatch_host_event(comp, &resize);
    resize_probe_pong(client, 2, probe, 411);
    assert(!root->resize.active && flush_live_resize(client, root, 411) == -1);

    WlSurface *child = toplevel(client, 20);
    REQUEST(client, 22, 1, 12);
    attach(client, child, 4);
    assert(display.relations[child->win_id].parent_id == root->win_id);
    assert(!display.relations[child->win_id].modal);

    WlSurface *dialog = toplevel(client, 30);
    REQUEST(client, 32, 1, 22);
    REQUEST(client, 3, 1, 40, 32);
    empty_request(client, 40, 1); // Explicit modality before map.
    client->pointer_focus_surface = child->obj_id;
    client->pointer_buttons = 1;
    attach(client, dialog, 4);
    assert(!client->pointer_focus_surface && !client->pointer_buttons);
    assert(display.relations[dialog->win_id].parent_id == child->win_id && display.relations[dialog->win_id].modal);

    attach(client, child, 0);
    assert(dialog->has_window && dialog->toplevel_parent_id == root->obj_id);
    assert(display.relations[dialog->win_id].parent_id == root->win_id && display.relations[dialog->win_id].modal);
    attach(client, child, 4);
    assert(!display.relations[child->win_id].parent_id && dialog->toplevel_parent_id == root->obj_id);
    empty_request(client, 40, 0); // Drop modality while keeping the parent.
    assert(display.relations[dialog->win_id].parent_id == root->win_id && !display.relations[dialog->win_id].modal);

    attach(client, root, 0);
    assert(dialog->has_window && !dialog->toplevel_parent_id && !display.relations[dialog->win_id].parent_id);
    REQUEST(client, 22, 1, 12); // An unmapped parent is equivalent to NULL.
    assert(!child->toplevel_parent_id);
    attach(client, root, 4);
    assert(!child->toplevel_parent_id && !dialog->toplevel_parent_id);
    assert(!root->fullscreen && display.fullscreen_requests == 2);

    REQUEST(client, 22, 1, 12);
    REQUEST(client, 12, 1, 22); // The requested parent would produce a cycle.
    assert(client->dead && !root->toplevel_parent_id);

    obj_find(client, 4)->data = NULL;
    client_destroy(client);
    close(sockets[1]);
    free(comp);
    puts("Wayland fullscreen, resize pacing, parent remapping, modal input and cycle rejection passed");
}
