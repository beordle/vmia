/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_pinch.c -o /tmp/wayland-pinch */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

static uint32_t expect_event(int fd, uint32_t id, uint16_t opcode, uint32_t *args, size_t count) {
    uint32_t header[2];
    assert(recv(fd, header, sizeof(header), MSG_DONTWAIT) == sizeof(header));
    assert((!id || header[0] == id) && (uint16_t)header[1] == opcode);
    assert(header[1] >> 16 == sizeof(header) + count * sizeof(*args));
    if (count)
        assert(recv(fd, args, count * sizeof(*args), MSG_DONTWAIT) == (ssize_t)(count * sizeof(*args)));
    return header[0];
}

static void expect_empty(int fd) {
    uint8_t byte;
    assert(recv(fd, &byte, 1, MSG_DONTWAIT) == -1 && errno == EAGAIN);
}

static void subscribe(WlClient *client, uint16_t opcode, uint32_t id) {
    const uint32_t request[] = {id, 4};
    handle_request(client, 6, opcode, (const uint8_t *)request, sizeof(request));
    WlObject *gesture = obj_find(client, id);
    assert(gesture && gesture->related_id == 4);
}

static void expect_begin(int fd, uint32_t id, uint32_t time) {
    uint32_t args[4];
    expect_event(fd, id, 0, args, 4);
    assert(args[0] && args[1] == time && args[2] == 5 && args[3] == 2);
}

static uint32_t expect_end(int fd, uint32_t id, int cancelled) {
    uint32_t args[3];
    uint32_t sender = expect_event(fd, id, 2, args, 3);
    assert(args[0] && args[2] == (uint32_t)cancelled);
    return sender;
}

int main(void) {
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    WlSurface *surface = calloc(1, sizeof(*surface));
    assert(comp && client && surface);
    assert(pthread_mutex_init(&comp->ev_lock, NULL) == 0);
    assert(pipe(comp->wake_pipe) == 0);
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    int peer = sockets[1];
    client->comp = comp;
    client->fd = sockets[0];
    comp->clients[0] = client;
    *surface = (WlSurface){.obj_id = 5, .win_id = 41, .has_window = 1, .pointer_extent = {0, 0, 300, 200}};
    assert(obj_add(client, 2, OBJ_REGISTRY, 1, NULL));
    assert(obj_add(client, 3, OBJ_SEAT, 5, NULL));
    assert(obj_add(client, 5, OBJ_SURFACE, 4, surface));
    uint32_t pointer = 4;
    handle_request(client, 3, 0, (const uint8_t *)&pointer, sizeof(pointer));

    send_registry_globals(client, 2);
    WlReader globals = {.p = client->out_buf, .end = client->out_buf + client->out_len};
    int advertised = 0;
    while (globals.p < globals.end) {
        uint32_t id, header, name, version;
        char interface[64];
        const uint8_t *start = globals.p;
        assert(rd_u32(&globals, &id) == 0 && rd_u32(&globals, &header) == 0);
        assert(id == 2 && (uint16_t)header == 0);
        assert(rd_u32(&globals, &name) == 0 && rd_str(&globals, interface, sizeof(interface)) == 0);
        assert(rd_u32(&globals, &version) == 0 && (size_t)(globals.p - start) == (header >> 16));
        if (name == GLOBAL_POINTER_GESTURES) advertised = version == 1 && !strcmp(interface, "zwp_pointer_gestures_v1");
    }
    assert(advertised);
    client->out_len = 0;

    WlMsg bind;
    msg_begin(&bind, 2, 0);
    msg_u32(&bind, GLOBAL_POINTER_GESTURES);
    msg_str(&bind, "zwp_pointer_gestures_v1");
    msg_u32(&bind, 1);
    msg_u32(&bind, 6);
    handle_request(client, 2, 0, bind.data + 8, bind.len - 8);
    subscribe(client, 0, 7); // GTK subscribes to both gesture objects.
    subscribe(client, 1, 8);
    assert(obj_find(client, 7)->kind == OBJ_POINTER_SWIPE && obj_find(client, 8)->kind == OBJ_POINTER_PINCH);

    HostDisplayCallbacks cb;
    wayland_compositor_callbacks(comp, &cb);
    cb.on_pointer_motion(cb.ctx, 41, 20, 30, 9);
    cb.on_pointer_pinch(cb.ctx, 41, HOST_PINCH_BEGIN, 1, 10);
    cb.on_pointer_pinch(cb.ctx, 41, HOST_PINCH_UPDATE, 1.25, 11);
    cb.on_pointer_pinch(cb.ctx, 41, HOST_PINCH_UPDATE, 1.5, 12);
    assert(comp->ev_count == 3);
    for (size_t i = 0; i < comp->ev_count; ++i) dispatch_host_event(comp, &comp->ev_queue[i]);
    comp->ev_count = 0;

    uint32_t args[5];
    expect_event(peer, 4, 0, args, 4); // wl_pointer.enter precedes pinch begin.
    expect_event(peer, 4, 2, args, 3);
    expect_event(peer, 4, 5, args, 0);
    expect_begin(peer, 8, 10);
    expect_event(peer, 8, 1, args, 5);
    assert(args[0] == 12 && args[1] == 0 && args[2] == 0 && args[3] == 384 && args[4] == 0);
    expect_empty(peer);

    subscribe(client, 1, 9); // A late resource must wait for the next begin.
    cb.on_pointer_pinch(cb.ctx, 41, HOST_PINCH_END, 1, 13);
    dispatch_host_event(comp, &comp->ev_queue[0]);
    comp->ev_count = 0;
    expect_end(peer, 8, 0);
    expect_empty(peer);

    HostEvent begin = {.kind = EV_POINTER_PINCH, .win_id = 41, .u1 = HOST_PINCH_BEGIN, .time_ms = 14};
    dispatch_host_event(comp, &begin);
    expect_begin(peer, 8, 14);
    expect_begin(peer, 9, 14);
    dispatch_host_event(comp, &(HostEvent){.kind = EV_POINTER_LEAVE, .win_id = 41});
    expect_end(peer, 8, 1);
    expect_end(peer, 9, 1);
    expect_event(peer, 4, 1, args, 2);
    expect_event(peer, 4, 5, args, 0);
    dispatch_host_event(comp, &begin);
    expect_empty(peer);

    dispatch_host_event(comp, &(HostEvent){.kind = EV_POINTER_MOTION, .win_id = 41, .x = 20, .y = 30});
    expect_event(peer, 4, 0, args, 4);
    expect_event(peer, 4, 2, args, 3);
    expect_event(peer, 4, 5, args, 0);
    dispatch_host_event(comp, &begin);
    expect_begin(peer, 8, 14);
    expect_begin(peer, 9, 14);
    const uint8_t empty_request = 0;
    handle_request(client, 4, 1, &empty_request, 0);
    client_flush(client);
    uint32_t first = expect_end(peer, 0, 1);
    uint32_t second = expect_end(peer, 0, 1);
    assert((first == 8 && second == 9) || (first == 9 && second == 8));
    expect_event(peer, 1, 1, args, 1); // wl_display.delete_id
    assert(args[0] == 4);
    assert(!obj_find(client, 7)->related_id && !obj_find(client, 8)->related_id && !obj_find(client, 9)->related_id);
    handle_request(client, 7, 0, &empty_request, 0);
    handle_request(client, 8, 0, &empty_request, 0);
    assert(!obj_find(client, 7) && !obj_find(client, 8));

    client_destroy(client);
    close(peer);
    close(comp->wake_pipe[0]);
    close(comp->wake_pipe[1]);
    pthread_mutex_destroy(&comp->ev_lock);
    free(comp);
    return 0;
}
