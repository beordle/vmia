/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_outputs.c -o /tmp/wayland-outputs */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    HostDisplayOutput outputs[2];
    size_t count;
    uint64_t revision;
    uint32_t fullscreen_display;
} TestDisplays;

static HostDisplayOutput *copy_outputs(void *ctx, size_t *count, uint64_t *revision) {
    TestDisplays *d = ctx;
    *count = d->count;
    *revision = d->revision;
    if (!*count) return NULL;
    HostDisplayOutput *copy = malloc(*count * sizeof(*copy));
    assert(copy);
    memcpy(copy, d->outputs, *count * sizeof(*copy));
    return copy;
}

static void request_fullscreen(void *ctx, uint32_t win_id, int fullscreen, uint32_t output) {
    assert(win_id == 41 && fullscreen);
    ((TestDisplays *)ctx)->fullscreen_display = output;
}

typedef struct {
    uint32_t id, opcode;
    uint32_t fields[80];
} Event;

static Event next_event(const void *bytes, size_t length, size_t *offset) {
    uint32_t header[2];
    assert(*offset + sizeof(header) <= length);
    const uint8_t *data = bytes;
    memcpy(header, data + *offset, sizeof(header));
    size_t size = header[1] >> 16;
    Event event = {.id = header[0], .opcode = header[1] & 0xffff};
    assert(size >= 8 && *offset + size <= length && size - 8 <= sizeof(event.fields));
    memcpy(event.fields, data + *offset + sizeof(header), size - sizeof(header));
    *offset += size;
    return event;
}

static Event expect_event(WlClient *c, size_t *offset, uint32_t id, uint32_t opcode) {
    Event event = next_event(c->out_buf, c->out_len, offset);
    assert(event.id == id && event.opcode == opcode);
    return event;
}

static void bind_global(WlClient *c, uint32_t registry, uint32_t global, const char *iface, uint32_t version, uint32_t id) {
    WlMsg request;
    msg_begin(&request, registry, 0);
    msg_u32(&request, global);
    msg_str(&request, iface);
    msg_u32(&request, version);
    msg_u32(&request, id);
    handle_request(c, registry, 0, request.data + 8, request.len - 8);
}

static void configure_location(WlClient *c, WlSurface *surface, HostSurfaceRect rect, uint64_t revision) {
    HostEvent event = {.kind = EV_WINDOW_LOCATION, .win_id = surface->win_id,
                       .location = {.revision = revision, .bounds = rect, .surface = rect}};
    dispatch_host_event(c->comp, &event);
}

int main(void) {
    int socket[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, socket) == 0);
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    assert(comp && client);
    TestDisplays d = {
        .outputs = {
            {.id = 501, .bounds = {0, 0, 1512, 982}, .scale = 2, .width_mm = 330, .height_mm = 210,
             .refresh_mhz = 60000, .description = "Retina"},
            {.id = 902, .bounds = {-1920, -200, 1920, 1080}, .scale = 1, .description = "External"},
        },
        .count = 2, .revision = 1,
    };
    comp->hal = (HostDisplayHal){.ctx = &d, .copy_outputs = copy_outputs, .win_set_fullscreen = request_fullscreen};
    comp->next_output_global = FIRST_OUTPUT_GLOBAL;
    refresh_display_outputs(comp);
    assert(comp->output_count == 2);
    uint32_t retina = comp->outputs[0].name, external = comp->outputs[1].name;

    comp->clients[0] = client;
    client->comp = comp;
    client->fd = socket[0];
    obj_add(client, 2, OBJ_REGISTRY, 1, NULL);
    send_registry_globals(client, 2);
    size_t offset = 0;
    unsigned outputs = 0;
    while (offset < client->out_len) {
        Event event = expect_event(client, &offset, 2, 0);
        if (!strcmp((const char *)&event.fields[2], "wl_output")) {
            assert(event.fields[0] == retina || event.fields[0] == external);
            assert(event.fields[5] == 4);
            outputs++;
        }
    }
    assert(outputs == 2);
    client->out_len = 0;

    bind_global(client, 2, retina, "wl_output", 4, 10);
    offset = 0;
    Event geometry = expect_event(client, &offset, 10, 0);
    assert(geometry.fields[2] == 330 && geometry.fields[3] == 210);
    Event mode = expect_event(client, &offset, 10, 1);
    assert(mode.fields[1] == 3024 && mode.fields[2] == 1964 && mode.fields[3] == 60000);
    assert(expect_event(client, &offset, 10, 3).fields[0] == 2);
    expect_event(client, &offset, 10, 4);
    expect_event(client, &offset, 10, 5);
    expect_event(client, &offset, 10, 2);
    assert(offset == client->out_len);
    client->out_len = 0;

    bind_global(client, 2, external, "wl_output", 4, 11);
    bind_global(client, 2, GLOBAL_XDG_OUTPUT, "zxdg_output_manager_v1", 3, 15);
    uint32_t xdg_args[] = {16, 11};
    handle_request(client, 15, 1, (const uint8_t *)xdg_args, sizeof(xdg_args));
    offset = 0;
    for (size_t i = 0; i < 6; ++i) next_event(client->out_buf, client->out_len, &offset);
    Event logical = expect_event(client, &offset, 16, 0);
    assert((int32_t)logical.fields[0] == -1920 && (int32_t)logical.fields[1] == -200);
    logical = expect_event(client, &offset, 16, 1);
    assert(logical.fields[0] == 1920 && logical.fields[1] == 1080);
    expect_event(client, &offset, 16, 3);
    expect_event(client, &offset, 16, 4);
    expect_event(client, &offset, 11, 2);
    assert(offset == client->out_len);
    client->out_len = 0;

    WlSurface *root = calloc(1, sizeof(*root));
    assert(root);
    *root = (WlSurface){.obj_id = 50, .win_id = 41, .has_window = 1, .xdg_toplevel_id = 51};
    obj_add(client, 50, OBJ_SURFACE, 4, root);
    obj_add(client, 51, OBJ_XDG_TOPLEVEL, 3, NULL)->aux_id = 50;
    seed_surface_outputs(client, root);
    offset = 0;
    assert(expect_event(client, &offset, 50, 0).fields[0] == 10);
    assert(root->output_count == 1 && surface_on_output(root, retina));
    client->out_len = 0;

    const uint32_t requested_output = 11;
    handle_request(client, 51, 11, (const uint8_t *)&requested_output, sizeof(requested_output));
    assert(d.fullscreen_display == 902);

    uint8_t wire[512];
    HostSurfaceRect rect = {-20, 10, 100, 80};
    configure_location(client, root, rect, 1);
    assert(root->output_count == 2);
    assert(recv(socket[1], wire, sizeof(wire), 0) == 12);
    offset = 0;
    Event event = next_event(wire, 12, &offset);
    assert(event.id == 50 && event.opcode == 0 && event.fields[0] == 11);

    rect.x = -120;
    configure_location(client, root, rect, 1);
    assert(root->output_count == 1 && surface_on_output(root, external));
    assert(recv(socket[1], wire, sizeof(wire), 0) == 12);
    offset = 0;
    event = next_event(wire, 12, &offset);
    assert(event.id == 50 && event.opcode == 1 && event.fields[0] == 10);

    // Dynamic scale/placement update keeps the logical global stable.
    d.outputs[1].bounds.y = -240;
    d.outputs[1].scale = 2;
    d.revision = 2;
    refresh_display_outputs(comp);
    assert(output_by_display(comp,902)->name == external);
    ssize_t bytes = recv(socket[1], wire, sizeof(wire), 0);
    assert(bytes > 0);
    int scale_changed = 0, logical_updated = 0, done = 0;
    for (offset = 0; offset < (size_t)bytes;) {
        event = next_event(wire, (size_t)bytes, &offset);
        assert(event.id == 11 || event.id == 16);
        if (event.id == 11 && event.opcode == 3) scale_changed = event.fields[0] == 2;
        if (event.id == 16 && event.opcode == 0) logical_updated = (int32_t)event.fields[1] == -240;
        if (event.id == 11 && event.opcode == 2) done = 1;
    }
    assert(scale_changed && logical_updated && done);
    configure_location(client, root, (HostSurfaceRect){0, 0, 100, 80}, 1);
    assert(surface_on_output(root, external)); // Ignore geometry relative to the old topology.

    // A newly bound resource receives the existing membership after its initial output data.
    bind_global(client, 2, external, "wl_output", 3, 17);
    offset = 0;
    expect_event(client, &offset, 17, 0);
    expect_event(client, &offset, 17, 1);
    expect_event(client, &offset, 17, 3);
    expect_event(client, &offset, 17, 2);
    assert(expect_event(client, &offset, 50, 0).fields[0] == 17);
    client->out_len = 0;

    d.count = 1;
    d.revision = 3;
    refresh_display_outputs(comp);
    assert(!root->output_count && !output_by_name(comp, external));
    assert(recv(socket[1], wire, sizeof(wire), 0) == 36);
    offset = 0;
    for (unsigned id = 11; id <= 17; id += 6) {
        event = next_event(wire, 36, &offset);
        assert(event.id == 50 && event.opcode == 1 && event.fields[0] == id);
    }
    event = next_event(wire, 36, &offset);
    assert(event.id == 2 && event.opcode == 1 && event.fields[0] == external);
    assert(obj_find(client, 11)->aux_id == 0 && obj_find(client, 16)->aux_id == 0);

    d.count = 2;
    d.revision = 4;
    refresh_display_outputs(comp);
    uint32_t reconnected = output_by_display(comp, 902)->name;
    assert(reconnected != external);
    assert(output_by_display(comp,501)->name == retina);
    assert(recv(socket[1], wire, sizeof(wire), 0) == 32); // A new registry global.

    bind_global(client, 2, reconnected, "wl_output", 4, 18);
    client->out_len = 0;
    WlSurface *child = calloc(1, sizeof(*child));
    assert(child);
    *child = (WlSurface){.obj_id = 52, .is_subsurface = 1, .subsurface = calloc(1, sizeof(WlSubsurface))};
    assert(child->subsurface);
    child->subsurface->parent = root;
    child->subsurface->visible = 1;
    obj_add(client, 52, OBJ_SURFACE, 4, child);
    for (size_t i = 0; i < SUB_STATE_COUNT; ++i) root->children[i] = child;
    root->scene.layers = calloc(1, sizeof(HostSurfaceLayer));
    assert(root->scene.layers);
    root->scene.count = root->scene.capacity = 1;
    root->scene.layers[0] = (HostSurfaceLayer){.id = 52, .rect = {-100, 0, 60, 40}};
    HostEvent moved = {.kind = EV_WINDOW_LOCATION, .win_id = root->win_id,
                       .location = {.revision = 4, .bounds = {-80, 0, 200, 100}, .surface = {20, 10, 100, 80}}};
    dispatch_host_event(comp, &moved);
    assert(root->output_count == 1 && surface_on_output(root, retina));
    assert(child->output_count == 1 && surface_on_output(child, reconnected));
    assert(recv(socket[1], wire, sizeof(wire), 0) == 24);
    moved.location.bounds = (HostSurfaceRect){0};
    dispatch_host_event(comp, &moved);
    assert(!root->output_count && !child->output_count);

    client_destroy(client);
    close(socket[1]);
    free(comp->outputs);
    free(comp);
    puts("Wayland output layout, scale, cross-display membership, hotplug and fullscreen output routing passed");
}
