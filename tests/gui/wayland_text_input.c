/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_text_input.c -o /tmp/wayland-text-input */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    HostTextInputState state;
    uint32_t window;
    char surrounding[HOST_TEXT_INPUT_MAX_BYTES + 1];
} TestTextInput;

static void record_state(void *ctx, uint32_t window, HostTextInputState state) {
    TestTextInput *record = ctx;
    record->window = window;
    record->state = state;
    if (state.surrounding) {
        strcpy(record->surrounding, state.surrounding);
        record->state.surrounding = record->surrounding;
    }
}

static void set_surrounding(WlClient *client, uint32_t id, const char *text, uint32_t cursor, uint32_t anchor) {
    WlMsg msg;
    msg_begin(&msg, id, 3);
    msg_str(&msg, text);
    msg_u32(&msg, cursor);
    msg_u32(&msg, anchor);
    handle_request(client, id, 3, msg.data + 8, msg.len - 8);
}

static WlReader next_event(WlReader *wire, uint32_t expected_id, uint16_t expected_opcode) {
    uint32_t id, header;
    assert(!rd_u32(wire, &id) && !rd_u32(wire, &header));
    assert(id == expected_id && (header & 0xffff) == expected_opcode);
    uint32_t size = header >> 16;
    assert(size >= 8 && (size_t)(wire->end - wire->p) >= size - 8);
    WlReader payload = {.p = wire->p, .end = wire->p + size - 8};
    wire->p = payload.end;
    return payload;
}

static uint32_t next_value(WlReader *p) {
    uint32_t value;
    assert(!rd_u32(p, &value));
    return value;
}

static WlReader receive_events(int socket, uint8_t *bytes, size_t size) {
    ssize_t length = recv(socket, bytes, size, MSG_DONTWAIT);
    assert(length > 0);
    return (WlReader){.p = bytes, .end = bytes + length};
}

static void expect_done(WlReader *wire, uint32_t id, uint32_t serial) {
    WlReader done = next_event(wire, id, 5);
    assert(next_value(&done) == serial && wire->p == wire->end);
}

int main(void) {
    int socket[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, socket) == 0);
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    WlSurface *surface = calloc(1, sizeof(*surface));
    assert(comp && client && surface);
    TestTextInput record = {0};
    comp->hal = (HostDisplayHal){.ctx = &record, .win_set_text_input = record_state};
    comp->clients[0] = client;
    client->fd = socket[0];
    client->comp = comp;
    *surface = (WlSurface){.obj_id = 3, .win_id = 41, .has_window = 1};
    assert(obj_add(client, 3, OBJ_SURFACE, 4, surface));
    assert(obj_add(client, 6, OBJ_TEXT_INPUT_MGR_V3, 1, NULL));
    const uint32_t first[] = {7, 5}, second[] = {8, 5};
    handle_request(client, 6, 1, (const uint8_t *)first, sizeof(first));
    handle_request(client, 6, 1, (const uint8_t *)second, sizeof(second));
    WlTextInput *input = obj_find(client, 7)->data;
    const uint8_t empty = 0;

    handle_request(client, 7, 1, &empty, 0);
    handle_request(client, 7, 7, &empty, 0);
    assert(!input->session && input->commit_serial == 1);
    HostEvent focus = {.kind = EV_FOCUS, .win_id = 41, .u1 = 1};
    dispatch_host_event(comp, &focus);
    uint8_t bytes[2048];
    WlReader wire = receive_events(socket[1], bytes, sizeof(bytes));
    WlReader enter = next_event(&wire, 7, 0);
    assert(next_value(&enter) == 3);
    enter = next_event(&wire, 8, 0);
    assert(next_value(&enter) == 3 && wire.p == wire.end);

    handle_request(client, 7, 1, &empty, 0);
    set_surrounding(client, 7, "A中🙂ZQ", 8, 4);
    const int32_t caret[] = {19, 24, 0, 18};
    handle_request(client, 7, 6, (const uint8_t *)caret, sizeof(caret));
    assert(!record.state.session);
    handle_request(client, 7, 7, &empty, 0);
    uint64_t session = record.state.session, revision = record.state.surrounding_revision;
    assert(session && revision && record.window == 41);
    assert(record.state.cursor == 8 && record.state.anchor == 4 && record.state.caret.height == 18);
    assert(!strcmp(record.state.surrounding, "A中🙂ZQ"));
    client_flush(client);
    wire = receive_events(socket[1], bytes, sizeof(bytes));
    expect_done(&wire, 7, 2);

    HostEvent edit = {.kind = EV_IME_EDIT, .win_id = 41, .w = 3, .h = 7,
                      .ime = {.session = session, .text = "拼🙂"}};
    dispatch_host_event(comp, &edit);
    wire = receive_events(socket[1], bytes, sizeof(bytes));
    WlReader preedit = next_event(&wire, 7, 2);
    char text[32];
    assert(!rd_str(&preedit, text, sizeof(text)) && !strcmp(text, "拼🙂"));
    assert(next_value(&preedit) == 3 && next_value(&preedit) == 7);
    expect_done(&wire, 7, 2);
    handle_request(client, 7, 6, (const uint8_t *)caret, sizeof(caret));
    handle_request(client, 7, 7, &empty, 0);
    client_flush(client);
    wire = receive_events(socket[1], bytes, sizeof(bytes));
    preedit = next_event(&wire, 7, 2);
    assert(!rd_str(&preedit, text, sizeof(text)) && !strcmp(text, "拼🙂"));
    expect_done(&wire, 7, 3);

    edit.ime.text = "界";
    edit.ime.surrounding_revision = revision;
    edit.u1 = 2; // This would split the UTF-8 encoding of 中.
    edit.u2 = 1;
    edit.u3 = 1;
    dispatch_host_event(comp, &edit);
    assert(recv(socket[1], bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    edit.u1 = 3;
    dispatch_host_event(comp, &edit);
    wire = receive_events(socket[1], bytes, sizeof(bytes));
    WlReader deletion = next_event(&wire, 7, 4);
    assert(next_value(&deletion) == 3 && next_value(&deletion) == 1);
    WlReader commit = next_event(&wire, 7, 3);
    assert(!rd_str(&commit, text, sizeof(text)) && !strcmp(text, "界"));
    preedit = next_event(&wire, 7, 2);
    assert(next_value(&preedit) == 0);
    expect_done(&wire, 7, 3);
    dispatch_host_event(comp, &edit);
    assert(recv(socket[1], bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);

    handle_request(client, 8, 1, &empty, 0);
    set_surrounding(client, 8, "private", 7, 7);
    const uint32_t password[] = {0x80, 8};
    handle_request(client, 8, 5, (const uint8_t *)password, sizeof(password));
    handle_request(client, 8, 7, &empty, 0);
    uint64_t second_session = record.state.session;
    assert(second_session && second_session != session && !record.state.surrounding && !input->session);
    client_flush(client);
    wire = receive_events(socket[1], bytes, sizeof(bytes));
    expect_done(&wire, 8, 1);
    dispatch_host_event(comp, &edit);
    assert(recv(socket[1], bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);
    edit = (HostEvent){.kind = EV_IME_EDIT, .win_id = 41, .u3 = 1,
                       .ime = {.session = second_session, .text = "好"}};
    dispatch_host_event(comp, &edit);
    wire = receive_events(socket[1], bytes, sizeof(bytes));
    commit = next_event(&wire, 8, 3);
    assert(!rd_str(&commit, text, sizeof(text)) && !strcmp(text, "好"));
    next_event(&wire, 8, 2);
    expect_done(&wire, 8, 1);

    focus.u1 = 0;
    dispatch_host_event(comp, &focus);
    assert(!record.state.session && !record.state.surrounding && !record.state.caret.height);
    wire = receive_events(socket[1], bytes, sizeof(bytes));
    next_event(&wire, 7, 1);
    next_event(&wire, 8, 1);
    assert(wire.p == wire.end);
    dispatch_host_event(comp, &edit);
    assert(recv(socket[1], bytes, sizeof(bytes), MSG_DONTWAIT) < 0 && errno == EAGAIN);

    client_destroy(client);
    close(socket[1]);
    free(comp);
    puts("Wayland text input commits, focus, UTF-8 replacement, privacy and stale edit rejection passed");
}
