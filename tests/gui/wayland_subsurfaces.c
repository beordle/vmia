/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_subsurfaces.c -o /tmp/wayland-subsurfaces */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    HostSurfaceRect geometry;
    HostSurfaceLayer layers[4];
    uint32_t colors[4];
    size_t count, root_index;
    int root_frames, child_updates, snapshots;
} TestDisplay;

static void *capture(void *ctx, const void *pixels, int32_t w, int32_t h, int32_t stride, int alpha) {
    TestDisplay *display = ctx;
    assert(w > 0 && h > 0 && stride >= w * 4 && !alpha);
    uint32_t *snapshot = malloc(sizeof(*snapshot));
    assert(snapshot);
    memcpy(snapshot, pixels, sizeof(*snapshot));
    ++display->snapshots;
    return snapshot;
}

static void release_frame(void *ctx, void *frame) {
    --((TestDisplay *)ctx)->snapshots;
    free(frame);
}

static int create_window(void *ctx, uint32_t id, const char *title, HostWindowKind kind,
                         HostSurfaceRect surface, HostSurfaceRect geometry, HostWindowSizeLimits limits,
                         int close, HostWindowRelation relation) {
    (void)ctx; (void)id; (void)title; (void)kind; (void)surface; (void)limits;
    assert(close && geometry.width == 100 && geometry.height == 80);
    assert(!relation.parent_id && !relation.modal);
    return 0;
}

static void record_tree(TestDisplay *display, const HostSurfaceTree *tree) {
    assert(tree->count <= 4 && tree->root_index <= tree->count);
    display->count = tree->count;
    display->root_index = tree->root_index;
    for (size_t i = 0; i < tree->count; ++i) {
        display->layers[i] = tree->layers[i];
        display->colors[i] = *(const uint32_t *)tree->layers[i].frame;
    }
}

static void present(void *ctx, uint32_t id, const void *pixels, int32_t w, int32_t h, int32_t stride,
                    int32_t scale, HostSurfaceRect surface, HostSurfaceRect geometry, HostWindowKind kind,
                    int alpha, HostFrameTiming timing, const HostSurfaceTree *tree) {
    (void)id; (void)pixels; (void)w; (void)h; (void)stride; (void)scale; (void)surface;
    (void)kind; (void)alpha; (void)timing;
    TestDisplay *display = ctx;
    display->geometry = geometry;
    ++display->root_frames;
    if (tree) record_tree(display, tree);
}

static void update_children(void *ctx, uint32_t id, HostSurfaceRect geometry,
                            HostWindowKind kind, const HostSurfaceTree *tree) {
    (void)id; (void)kind;
    TestDisplay *display = ctx;
    display->geometry = geometry;
    ++display->child_updates;
    record_tree(display, tree);
}

#define REQUEST(client, id, opcode, ...) do { \
    const uint32_t args[] = {__VA_ARGS__}; \
    handle_request(client, id, opcode, (const uint8_t *)args, sizeof(args)); \
} while (0)

static WlSurface *make_surface(WlClient *c, uint32_t id) {
    WlSurface *s = calloc(1, sizeof(*s));
    assert(s);
    s->obj_id = id;
    s->buffer_scale = 1;
    assert(obj_add(c, id, OBJ_SURFACE, 4, s));
    return s;
}

static void attach(WlClient *c, WlSurface *s, uint32_t id) {
    REQUEST(c, s->obj_id, 1, id, 0, 0);
    surface_commit(c, s);
}

static void destroy(WlClient *c, uint32_t id) {
    const uint8_t empty = 0;
    handle_request(c, id, 0, &empty, 0);
}

static void expect_hit(WlClient *c, WlSurface *root, double x, double y,
                       WlSurface *expected, double local_x, double local_y) {
    assert(surface_at_pointer(c, root, &x, &y) == expected);
    assert(x == local_x && y == local_y);
}

int main(void) {
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *c = calloc(1, sizeof(*c));
    assert(comp && c);
    TestDisplay display = {0};
    comp->hal = (HostDisplayHal){
        .ctx = &display, .win_create = create_window, .win_present_argb = present,
        .win_set_subsurfaces = update_children, .capture_surface_argb = capture,
        .release_surface_frame = release_frame,
    };
    comp->clients[0] = c;
    c->comp = comp;
    c->fd = sockets[0];
    obj_add(c, 2, OBJ_SUBCOMPOSITOR, 1, NULL);
    obj_add(c, 3, OBJ_XDG_WM_BASE, 3, NULL);

    uint32_t pixels[100 * 80] = {0};
    WlShmMapping mapping = {.mapped = pixels, .size = sizeof(pixels)};
    WlShmPool pool = {.mapping = &mapping};
    WlBuffer root_buffer = {.pool = &pool, .width = 100, .height = 80, .stride = 400, .obj_id = 4};
    WlBuffer child_buffer = {.pool = &pool, .width = 60, .height = 40, .stride = 240, .format = 1, .obj_id = 5};
    obj_add(c, 4, OBJ_BUFFER, 1, &root_buffer);
    obj_add(c, 5, OBJ_BUFFER, 1, &child_buffer);

    WlSurface *root = make_surface(c, 10);
    WlSurface *below = make_surface(c, 11);
    WlSurface *above = make_surface(c, 12);
    WlSurface *nested = make_surface(c, 13);
    REQUEST(c, 3, 2, 20, 10);
    REQUEST(c, 20, 1, 21);
    REQUEST(c, 20, 3, 0, 0, 100, 80);
    REQUEST(c, 2, 1, 31, 11, 10);
    REQUEST(c, 2, 1, 32, 12, 10);
    REQUEST(c, 2, 1, 33, 13, 12);
    REQUEST(c, 31, 1, (uint32_t)-20, 10);
    REQUEST(c, 31, 3, 10);
    REQUEST(c, 32, 1, 20, 15);
    REQUEST(c, 33, 1, 25, 5);
    REQUEST(c, 33, 5, 0); // Desync is inherited from the immediate parent.
    REQUEST(c, 13, 3, 40);
    REQUEST(c, 13, 3, 41);

    pixels[0] = 1;
    attach(c, below, 5);
    pixels[0] = 2;
    attach(c, nested, 5);
    pixels[0] = 3;
    attach(c, above, 5);
    pixels[0] = 4;
    assert(display.snapshots == 3 && !display.root_frames && !display.child_updates);
    flush_due_surface_events(comp);
    assert(obj_find(c, 40) && obj_find(c, 41));

    attach(c, root, 4);
    assert(display.root_frames == 1 && !display.child_updates && display.count == 3);
    assert(display.root_index == 1 && display.layers[0].id == 11 && display.layers[1].id == 12);
    assert(display.layers[2].id == 13 && display.layers[2].rect.x == 45 && display.layers[2].rect.y == 20);
    assert(display.geometry.width == 100 && display.geometry.height == 80);
    assert(display.colors[0] == 1 && display.colors[1] == 3 && display.colors[2] == 2);
    flush_due_surface_events(comp);
    assert(!obj_find(c, 40) && !obj_find(c, 41));
    expect_hit(c, root, -10, 20, below, 10, 10);
    expect_hit(c, root, 10, 20, root, 10, 20);
    expect_hit(c, root, 50, 26, nested, 5, 6);
    expect_hit(c, root, 102, 58, nested, 57, 38);

    REQUEST(c, 33, 1, 31, 5);
    surface_commit(c, above); // Latch the nested position in the synchronized parent.
    REQUEST(c, 33, 1, 38, 5);
    REQUEST(c, 31, 2, 12); // Move the lower branch above the upper branch at the root commit.
    expect_hit(c, root, 30, 20, above, 10, 5);
    surface_commit(c, root);
    assert(display.child_updates == 1 && display.root_index == 0 && display.layers[0].id == 12);
    assert(display.layers[1].rect.x == 51 && display.layers[2].id == 11);
    expect_hit(c, root, 30, 20, below, 50, 10);

    REQUEST(c, 32, 5, 0); // Both descendants now update independently.
    WlRegion empty = {0};
    obj_add(c, 42, OBJ_REGION, 1, &empty);
    REQUEST(c, 13, 5, 42);
    expect_hit(c, root, 53, 25, nested, 2, 5);
    surface_commit(c, nested);
    expect_hit(c, root, 53, 25, above, 33, 10);
    REQUEST(c, 13, 5, 0);
    pixels[0] = 7;
    attach(c, nested, 5);
    assert(display.colors[1] == 7 && display.layers[1].rect.x == 51);
    surface_commit(c, above);
    assert(display.layers[1].rect.x == 58);
    assert(display.root_frames == 1);

    HostEvent motion = {.kind = EV_POINTER_MOTION, .win_id = root->win_id, .x = 62, .y = 27};
    dispatch_host_event(comp, &motion);
    assert(c->pointer_focus_surface == nested->obj_id);
    HostEvent button = {.kind = EV_POINTER_BUTTON, .win_id = root->win_id, .u1 = DISPLAY_BTN_LEFT, .u2 = 1};
    dispatch_host_event(comp, &button);
    motion.x = 3;
    dispatch_host_event(comp, &motion);
    assert(c->pointer_focus_surface == nested->obj_id && c->pointer_buttons && !c->pointer_inside);
    button.u2 = 0;
    dispatch_host_event(comp, &button);
    assert(!c->pointer_focus_surface && !c->pointer_buttons);

    attach(c, above, 0);
    assert(display.count == 1 && !nested->subsurface->visible);
    attach(c, above, 5);
    assert(display.count == 3 && nested->subsurface->visible);
    destroy(c, 32);
    assert(display.count == 1 && !nested->subsurface->visible);
    destroy(c, 10);
    assert(!below->subsurface->parent && !below->subsurface->visible);

    assert(!c->dead);
    obj_find(c, 4)->data = obj_find(c, 5)->data = obj_find(c, 42)->data = NULL;
    client_destroy(c);
    assert(!display.snapshots);
    close(sockets[1]);
    free(comp);
    puts("Subsurface commits, stacking, frame ownership, input, and unmap passed");
}
