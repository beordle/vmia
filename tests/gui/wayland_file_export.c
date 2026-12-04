/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_file_export.c -o /tmp/wayland-file-export */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    uint64_t id;
    unsigned launches, cancelled;
} TestExport;

static const char file_uris[] = "file:///tmp/first%20file.txt\r\nfile:///root/second.txt\r\n";

static void launch(void *ctx, uint32_t window, uint64_t id, const char *uris) {
    TestExport *result = ctx;
    assert(window == 41 && !strcmp(uris, file_uris));
    result->id = id;
    ++result->launches;
}

static void cancel(void *ctx, uint32_t window, uint64_t id) {
    TestExport *result = ctx;
    assert(window == 41 && id == result->id);
    ++result->cancelled;
}

static void drain(int fd) {
    uint8_t bytes[1024];
    while (recv(fd, bytes, sizeof(bytes), MSG_DONTWAIT) > 0) {}
}

static int accept_pipe(int peer, uint32_t source) {
    uint32_t header[2];
    struct iovec iov = {.iov_base = header, .iov_len = sizeof(header)};
    union { struct cmsghdr align; uint8_t bytes[CMSG_SPACE(sizeof(int))]; } control;
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    assert(recvmsg(peer, &msg, MSG_WAITALL) == sizeof(header));
    assert(header[0] == source && (header[1] & 0xffff) == 1);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    assert(cm && cm->cmsg_type == SCM_RIGHTS);
    int fd;
    memcpy(&fd, CMSG_DATA(cm), sizeof(fd));
    size_t length = (header[1] >> 16) - sizeof(header);
    uint8_t bytes[40];
    assert(length <= sizeof(bytes) && recv(peer, bytes, length, MSG_WAITALL) == (ssize_t)length);
    WlReader reader = {.p = bytes, .end = bytes + length};
    char mime[32];
    assert(rd_str(&reader, mime, sizeof(mime)) == 0 && !strcmp(mime, file_uri_mime));
    return fd;
}

static void expect_source_event(int peer, uint32_t source, uint32_t opcode) {
    uint32_t header[2];
    assert(recv(peer, header, sizeof(header), MSG_WAITALL) == sizeof(header));
    assert(header[0] == source && header[1] == ((8u << 16) | opcode));
}

static void create_source(WlClient *client, uint32_t id) {
    WlDataSource *source = calloc(1, sizeof(*source));
    assert(source);
    *source = (WlDataSource){.obj_id = id, .mimes = {"text/uri-list"}, .mime_count = 1,
                             .actions = DND_COPY, .actions_set = 1};
    assert(obj_add(client, id, OBJ_DATA_SOURCE, 3, source));
}

static void start_drag(WlClient *client, uint32_t id, uint32_t serial) {
    uint32_t request[] = {id, 3, 6, serial};
    handle_request(client, 2, 0, (const uint8_t *)request, sizeof(request));
}

int main(void) {
    int fd[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, fd) == 0);
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    WlSurface *root = calloc(1, sizeof(*root));
    WlSurface *icon = calloc(1, sizeof(*icon));
    assert(comp && client && root && icon);
    TestExport result = {0};
    comp->hal = (HostDisplayHal){.ctx = &result, .win_begin_file_export = launch, .win_cancel_file_export = cancel};
    comp->clients[0] = client;
    client->comp = comp;
    client->fd = fd[0];
    client->pointer_ids[0] = 4;
    client->pointer_count = 1;
    *root = (WlSurface){.obj_id = 3, .win_id = 41, .has_window = 1, .pointer_extent = {0, 0, 200, 150}};
    icon->obj_id = 6;
    assert(obj_add(client, 2, OBJ_DATA_DEVICE, 3, NULL));
    assert(obj_add(client, 3, OBJ_SURFACE, 4, root));
    assert(obj_add(client, 4, OBJ_POINTER, 5, NULL));
    assert(obj_add(client, 6, OBJ_SURFACE, 4, icon));
    create_source(client, 7);

    HostEvent motion = {.kind = EV_POINTER_MOTION, .win_id = 41, .x = 30, .y = 40};
    dispatch_host_event(comp, &motion);
    HostEvent button = {.kind = EV_POINTER_BUTTON, .win_id = 41, .u1 = DISPLAY_BTN_LEFT, .u2 = 1};
    dispatch_host_event(comp, &button);
    drain(fd[1]);
    assert(client->pointer_left_serial && client->pointer_buttons == 1);
    start_drag(client, 7, client->pointer_left_serial - 1);
    assert(!comp->file_export.id && !icon->is_drag_icon);
    start_drag(client, 7, client->pointer_left_serial);
    assert(comp->file_export.id && icon->is_drag_icon);
    client_flush(client);
    int writer = accept_pipe(fd[1], 7);
    assert(write(writer, file_uris, strlen(file_uris)) == (ssize_t)strlen(file_uris));
    close(writer);
    read_file_export_uris(comp);
    read_file_export_uris(comp);
    assert(result.launches == 1 && client->pointer_buttons == 1);

    HostEvent native = {.kind = EV_FILE_EXPORT, .win_id = 41, .u1 = HOST_FILE_EXPORT_STARTED, .drag.id = result.id};
    dispatch_host_event(comp, &native);
    assert(comp->file_export.phase == EXPORT_DRAGGING && !client->pointer_buttons && !comp->pointer_client);
    drain(fd[1]);
    dispatch_host_event(comp, &motion);
    assert(!comp->pointer_client);
    native.u1 = HOST_FILE_EXPORT_DROPPED;
    dispatch_host_event(comp, &native);
    expect_source_event(fd[1], 7, 3);
    native.u1 = HOST_FILE_EXPORT_FINISHED;
    dispatch_host_event(comp, &native);
    expect_source_event(fd[1], 7, 4);
    assert(!comp->file_export.id);

    dispatch_host_event(comp, &motion);
    dispatch_host_event(comp, &button);
    drain(fd[1]);
    create_source(client, 8);
    start_drag(client, 8, client->pointer_left_serial);
    client_flush(client);
    writer = accept_pipe(fd[1], 8);
    assert(write(writer, file_uris, strlen(file_uris)) == (ssize_t)strlen(file_uris));
    close(writer);
    read_file_export_uris(comp);
    read_file_export_uris(comp);
    assert(result.launches == 2);
    button.u2 = 0;
    dispatch_host_event(comp, &button);
    expect_source_event(fd[1], 8, 2);
    assert(result.cancelled == 1 && !comp->file_export.id);

    client_destroy(client);
    close(fd[1]);
    free(comp);
    puts("Wayland file export validates drag grabs and reports native copy, finish and cancellation");
}
