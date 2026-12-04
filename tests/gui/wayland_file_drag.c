/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_file_drag.c -o /tmp/wayland-file-drag */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    uint32_t window;
    uint64_t id;
    HostFileDragStatus status;
} TestDrag;

static void record_status(void *ctx, uint32_t window, uint64_t id, HostFileDragStatus status) {
    *(TestDrag *)ctx = (TestDrag){window, id, status};
}

static WlReader read_events(int peer, uint8_t *bytes, size_t size) {
    ssize_t length = recv(peer, bytes, size, MSG_DONTWAIT);
    assert(length > 0);
    return (WlReader){.p = bytes, .end = bytes + length};
}

static uint32_t take_u32(WlReader *reader) {
    uint32_t value;
    assert(!rd_u32(reader, &value));
    return value;
}

static WlReader expect_event(WlReader *wire, uint32_t id, unsigned opcode) {
    assert(take_u32(wire) == id);
    uint32_t header = take_u32(wire);
    uint32_t length = header >> 16;
    assert((header & 0xffff) == opcode && length >= 8 && (size_t)(wire->end - wire->p) >= length - 8);
    WlReader event = {.p = wire->p, .end = wire->p + length - 8};
    wire->p = event.end;
    return event;
}

static void accept_files(WlClient *client, uint32_t id, uint32_t serial) {
    WlMsg msg;
    msg_begin(&msg, id, 0);
    msg_u32(&msg, serial);
    msg_str(&msg, file_uri_mime);
    handle_request(client, id, 0, msg.data + 8, msg.len - 8);
}

static void set_actions(WlClient *client, uint32_t id, uint32_t action) {
    const uint32_t args[] = {action, action};
    handle_request(client, id, 4, (const uint8_t *)args, sizeof(args));
}

static void read_drop_payload(WaylandCompositor *comp, WlClient *client, uint32_t id, WlDataOffer *offer,
                              const char *expected) {
    int pipe_fds[2];
    assert(pipe(pipe_fds) == 0);
    assert(receive_file_drag(client, id, offer, file_uri_mime, pipe_fds[1]));
    handle_data_write(&comp->data_writes[0]);
    char bytes[256];
    ssize_t length = read(pipe_fds[0], bytes, sizeof(bytes));
    assert(length == (ssize_t)strlen(expected) && !memcmp(bytes, expected, (size_t)length));
    assert(read(pipe_fds[0], bytes, sizeof(bytes)) == 0);
    close(pipe_fds[0]);
}

int main(void) {
    int socket[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, socket) == 0);
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    WlSurface *surface = calloc(1, sizeof(*surface));
    assert(comp && client && surface);
    TestDrag result = {0};
    client->fd = socket[0];
    client->comp = comp;
    client->data_device_count = 1;
    client->data_device_ids[0] = 2;
    comp->clients[0] = client;
    comp->hal = (HostDisplayHal){.ctx = &result, .win_set_file_drag_status = record_status};
    *surface = (WlSurface){.obj_id = 3, .win_id = 41, .has_window = 1, .pointer_extent = {0, 0, 200, 150}};
    assert(obj_add(client, 2, OBJ_DATA_DEVICE, 3, NULL));
    assert(obj_add(client, 3, OBJ_SURFACE, 4, surface));
    char uri_list[] = "file:///run/vmia-drops/abc/1/first%20%23.txt\r\nfile:///run/vmia-drops/abc/2/second.txt\r\n";

    HostEvent event = {.kind = EV_FILE_DRAG, .win_id = 41, .u1 = HOST_FILE_DRAG_ENTER,
                       .x = 5.5, .y = 7, .time_ms = 90, .drag = {.id = 51, .uris = uri_list}};
    dispatch_host_event(comp, &event);
    assert(result.id == 51 && result.window == 41 && result.status == HOST_FILE_DRAG_PENDING);
    assert(!comp->pointer_client && !comp->keyboard_client && !obj_find(client, 2)->aux_id);
    uint8_t bytes[1024];
    WlReader wire = read_events(socket[1], bytes, sizeof(bytes));
    WlReader payload = expect_event(&wire, 2, 0);
    uint32_t id = take_u32(&payload);
    payload = expect_event(&wire, id, 0);
    char mime[64];
    assert(!rd_str(&payload, mime, sizeof(mime)) && !strcmp(mime, file_uri_mime));
    payload = expect_event(&wire, id, 1);
    assert(take_u32(&payload) == DND_COPY);
    payload = expect_event(&wire, 2, 1);
    uint32_t serial = take_u32(&payload);
    assert(take_u32(&payload) == 3 && take_u32(&payload) == (uint32_t)wl_fixed(5.5));
    assert(take_u32(&payload) == (uint32_t)wl_fixed(7) && take_u32(&payload) == id);
    payload = expect_event(&wire, 2, 3);
    assert(take_u32(&payload) == 90 && wire.p == wire.end);
    WlDataOffer *offer = obj_find(client, id)->data;
    read_drop_payload(comp, client, id, offer, uri_list);

    accept_files(client, id, serial - 1);
    assert(!offer->accepted);
    accept_files(client, id, serial);
    set_actions(client, id, 2); // Move cannot be negotiated with a copy-only host source.
    assert(result.status == HOST_FILE_DRAG_REJECTED);
    set_actions(client, id, DND_COPY);
    assert(result.status == HOST_FILE_DRAG_COPY);
    client_flush(client);
    wire = read_events(socket[1], bytes, sizeof(bytes));
    payload = expect_event(&wire, id, 2);
    assert(take_u32(&payload) == DND_COPY && wire.p == wire.end);

    event.u1 = HOST_FILE_DRAG_DROP;
    event.x = 200;
    dispatch_host_event(comp, &event);
    assert(result.status == HOST_FILE_DRAG_REJECTED && !comp->file_drag.id);
    wire = read_events(socket[1], bytes, sizeof(bytes));
    expect_event(&wire, 2, 2);
    assert(wire.p == wire.end && !file_drag_offer_is_target(client, id, offer));

    event.u1 = HOST_FILE_DRAG_ENTER;
    event.x = 5;
    event.drag.id = 52;
    dispatch_host_event(comp, &event);
    wire = read_events(socket[1], bytes, sizeof(bytes));
    payload = expect_event(&wire, 2, 0);
    id = take_u32(&payload);
    offer = obj_find(client, id)->data;
    accept_files(client, id, offer->enter_serial);
    set_actions(client, id, DND_COPY);
    client_flush(client);
    wire = read_events(socket[1], bytes, sizeof(bytes));
    expect_event(&wire, id, 2);
    event.u1 = HOST_FILE_DRAG_DROP;
    dispatch_host_event(comp, &event);
    assert(result.status == HOST_FILE_DRAG_STAGING && !offer->dropped_uris);
    assert(recv(socket[1], bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    event.u1 = HOST_FILE_DRAG_READY;
    event.drag.id = 51;
    dispatch_host_event(comp, &event);
    assert(!offer->dropped_uris);
    event.drag.id = 52;
    dispatch_host_event(comp, &event);
    assert(offer->dropped_uris && !comp->file_drag.id);
    wire = read_events(socket[1], bytes, sizeof(bytes));
    expect_event(&wire, 2, 4);
    expect_event(&wire, 2, 2);
    assert(wire.p == wire.end);
    read_drop_payload(comp, client, id, offer, uri_list);
    const uint8_t empty = 0;
    handle_request(client, id, 3, &empty, 0);
    assert(offer->finished && !offer->dropped_uris);

    client_destroy(client);
    close(socket[1]);
    free(comp);
    puts("Wayland host file drop hit testing, action negotiation, staging and URI transfer passed");
}
