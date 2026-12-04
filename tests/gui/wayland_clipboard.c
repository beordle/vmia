/* Build with: cc -std=c11 -Wall -Wextra -Werror tests/gui/wayland_clipboard.c -o /tmp/wayland-clipboard */
#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

enum { IMAGE_SIZE = 160 * 1024 };

typedef struct {
    uint64_t revision;
    unsigned writes, file_requests;
    uint8_t image[IMAGE_SIZE];
} TestClipboard;

static void copy_bytes(HostClipboardData *data, const void *bytes, size_t length) {
    data->bytes = malloc(length);
    assert(data->bytes);
    memcpy(data->bytes, bytes, length);
    data->length = length;
}

static int copy_host(void *ctx, uint64_t *revision, HostClipboardData data[HOST_CLIPBOARD_FORMAT_COUNT], int *has_files) {
    TestClipboard *host = ctx;
    if (host->revision == *revision) return 0;
    *revision = host->revision;
    *has_files = host->revision == 4;
    if (host->revision == 1) {
        copy_bytes(&data[HOST_CLIPBOARD_HTML], "<b>host</b>", 11);
        copy_bytes(&data[HOST_CLIPBOARD_PNG], host->image, sizeof(host->image));
    } else if (host->revision == 2) {
        copy_bytes(&data[HOST_CLIPBOARD_TEXT], "replacement", 11);
    }
    return 1;
}

static int receive_files(void *ctx, uint64_t revision, int copied_files, int fd) {
    TestClipboard *host = ctx;
    assert(revision == 4);
    const char *result = copied_files ? "copy\nfile:///run/vmia-drops/example/" : "file:///run/vmia-drops/example/\r\n";
    assert(write(fd, result, strlen(result)) == (ssize_t)strlen(result));
    close(fd);
    ++host->file_requests;
    return 1;
}

static void write_host(void *ctx, uint64_t revision, const HostClipboardData data[HOST_CLIPBOARD_FORMAT_COUNT]) {
    TestClipboard *host = ctx;
    assert(revision == 2);
    assert(data[HOST_CLIPBOARD_TEXT].length == 5 && !memcmp(data[HOST_CLIPBOARD_TEXT].bytes, "guest", 5));
    assert(data[HOST_CLIPBOARD_HTML].length == 12 && !memcmp(data[HOST_CLIPBOARD_HTML].bytes, "<b>guest</b>", 12));
    assert(data[HOST_CLIPBOARD_PNG].length == 4 && !memcmp(data[HOST_CLIPBOARD_PNG].bytes, "\x89\0\0\x12", 4));
    assert(!data[HOST_CLIPBOARD_RTF].bytes);
    host->writes++;
}

static WlClient *add_client(WaylandCompositor *comp, size_t index, int *peer) {
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    WlClient *client = calloc(1, sizeof(*client));
    assert(client);
    client->comp = comp;
    client->fd = sockets[0];
    client->data_device_ids[0] = 2;
    client->data_device_count = 1;
    assert(obj_add(client, 2, OBJ_DATA_DEVICE, 3, NULL));
    comp->clients[index] = client;
    *peer = sockets[1];
    return client;
}

static void drain_events(int fd) {
    uint8_t bytes[4096];
    while (recv(fd, bytes, sizeof(bytes), MSG_DONTWAIT) > 0) {}
}

static int receive_source_request(int socket, uint32_t source, const char *mime) {
    uint32_t header[2];
    struct iovec iov = {.iov_base = header, .iov_len = sizeof(header)};
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int))];
    } control = {0};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    assert(recvmsg(socket, &msg, MSG_WAITALL) == sizeof(header));
    assert(header[0] == source && (header[1] & 0xffff) == 1);
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    assert(cm && cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS);
    int fd;
    memcpy(&fd, CMSG_DATA(cm), sizeof(fd));

    uint8_t payload[128];
    size_t length = (header[1] >> 16) - sizeof(header);
    assert(length <= sizeof(payload));
    assert(recv(socket, payload, length, MSG_WAITALL) == (ssize_t)length);
    WlReader reader = {.p = payload, .end = payload + length};
    char name[64];
    assert(rd_str(&reader, name, sizeof(name)) == 0 && !strcmp(name, mime));
    return fd;
}

static void add_source(WlClient *client, uint32_t id) {
    WlDataSource *source = calloc(1, sizeof(*source));
    assert(source);
    *source = (WlDataSource){.obj_id = id, .mime_count = 4, .mimes = {
        "text/plain", "text/plain;charset=utf-8", "text/html", "image/png",
    }};
    assert(obj_add(client, id, OBJ_DATA_SOURCE, 3, source));
}

int main(void) {
    TestClipboard *host = calloc(1, sizeof(*host));
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    assert(host && comp);
    host->revision = 1;
    for (size_t i = 0; i < IMAGE_SIZE; ++i) host->image[i] = (uint8_t)(i * 17);
    comp->hal = (HostDisplayHal){.ctx = host, .clipboard_copy = copy_host, .clipboard_write = write_host,
                                 .clipboard_receive_files = receive_files};
    int first_peer, second_peer;
    WlClient *first = add_client(comp, 0, &first_peer);
    WlClient *second = add_client(comp, 1, &second_peer);
    comp->keyboard_client = first;
    refresh_host_clipboard(comp);
    uint32_t offer_id = obj_find(first, 2)->aux_id;
    assert(offer_id && !obj_find(second, 2)->aux_id);
    WlDataOffer *offer = obj_find(first, offer_id)->data;

    int pipe_fds[2];
    assert(pipe(pipe_fds) == 0 && fcntl(pipe_fds[0], F_SETFL, O_NONBLOCK) == 0);
    assert(receive_clipboard(first, offer_id, offer, "image/png", pipe_fds[1]));
    handle_data_write(&comp->data_writes[0]);
    assert(comp->data_writes[0].clipboard && comp->data_writes[0].offset > 0);
    host->revision = 2;
    comp->keyboard_client = second;
    refresh_host_clipboard(comp);
    assert(obj_find(second, 2)->aux_id);
    assert(!receive_clipboard(first, offer_id, offer, "image/png", pipe_fds[1]));

    size_t received = 0;
    for (size_t i = 0; i < IMAGE_SIZE / 512 && received < IMAGE_SIZE; ++i) {
        uint8_t bytes[32768];
        ssize_t length = read(pipe_fds[0], bytes, sizeof(bytes));
        if (length > 0) {
            assert((size_t)length <= IMAGE_SIZE - received);
            assert(!memcmp(bytes, host->image + received, (size_t)length));
            received += (size_t)length;
        }
        if (comp->data_writes[0].clipboard) handle_data_write(&comp->data_writes[0]);
    }
    assert(received == IMAGE_SIZE && !comp->data_writes[0].clipboard);
    close(pipe_fds[0]);

    offer_id = obj_find(second, 2)->aux_id;
    offer = obj_find(second, offer_id)->data;
    assert(pipe(pipe_fds) == 0);
    assert(!receive_clipboard(second, offer_id, offer, "image/png", pipe_fds[1]));
    assert(receive_clipboard(second, offer_id, offer, "UTF8_STRING", pipe_fds[1]));
    close(pipe_fds[0]);
    handle_data_write(&comp->data_writes[0]);
    assert(!comp->data_writes[0].clipboard);

    add_source(first, 3);
    select_clipboard(first, 3);
    assert(!comp->selection_client && !comp->clipboard_import.pending);

    drain_events(second_peer);
    add_source(second, 3);
    select_clipboard(second, 3);
    assert(comp->selection_client == second && comp->clipboard_import.pending == 3);
    client_flush(second);
    int text = receive_source_request(second_peer, 3, "text/plain;charset=utf-8");
    int html = receive_source_request(second_peer, 3, "text/html");
    int png = receive_source_request(second_peer, 3, "image/png");
    assert(write(text, "guest", 5) == 5);
    close(text);
    handle_clipboard_read(comp, HOST_CLIPBOARD_TEXT);
    handle_clipboard_read(comp, HOST_CLIPBOARD_TEXT);
    assert(!host->writes && comp->clipboard_import.pending == 2);
    assert(write(html, "<b>guest</b>", 12) == 12);
    close(html);
    handle_clipboard_read(comp, HOST_CLIPBOARD_HTML);
    handle_clipboard_read(comp, HOST_CLIPBOARD_HTML);
    assert(!host->writes && comp->clipboard_import.pending == 1);
    assert(write(png, "\x89\0\0\x12", 4) == 4);
    close(png);
    handle_clipboard_read(comp, HOST_CLIPBOARD_PNG);
    handle_clipboard_read(comp, HOST_CLIPBOARD_PNG);
    assert(host->writes == 1 && !comp->clipboard_import.pending);

    drain_events(second_peer);
    add_source(second, 4);
    select_clipboard(second, 4);
    client_flush(second);
    uint32_t cancelled[2];
    assert(recv(second_peer, cancelled, sizeof(cancelled), MSG_WAITALL) == sizeof(cancelled));
    assert(cancelled[0] == 3 && (cancelled[1] & 0xffff) == 2);
    text = receive_source_request(second_peer, 4, "text/plain;charset=utf-8");
    html = receive_source_request(second_peer, 4, "text/html");
    png = receive_source_request(second_peer, 4, "image/png");
    assert(write(text, "obsolete", 8) == 8);
    handle_clipboard_read(comp, HOST_CLIPBOARD_TEXT);
    assert(comp->clipboard_import.pending == 3);
    host->revision = 3; // The macOS clipboard was externally cleared.
    refresh_host_clipboard(comp);
    assert(!comp->selection_client && !comp->clipboard_import.pending && host->writes == 1);
    assert(!obj_find(second, 2)->aux_id && !clipboard_has_data(comp->clipboard));
    close(text);
    close(html);
    close(png);

    host->revision = 4;
    refresh_host_clipboard(comp);
    offer_id = obj_find(second, 2)->aux_id;
    assert(offer_id && !host->file_requests);
    offer = obj_find(second, offer_id)->data;
    assert(pipe(pipe_fds) == 0);
    assert(receive_clipboard(second, offer_id, offer, copied_files_mime, pipe_fds[1]));
    char selection[64] = {0};
    const char expected[] = "copy\nfile:///run/vmia-drops/example/";
    assert(read(pipe_fds[0], selection, sizeof(selection)) == sizeof(expected) - 1);
    assert(!strcmp(selection, expected));
    close(pipe_fds[0]);
    assert(host->file_requests == 1);
    host->revision = 5;
    refresh_host_clipboard(comp);
    assert(!receive_clipboard(second, offer_id, offer, file_uri_mime, -1));

    client_destroy(first);
    client_destroy(second);
    clipboard_release(comp->clipboard);
    close(first_peer);
    close(second_peer);
    free(host);
    free(comp);
    puts("Wayland clipboard formats, native copy precedence, transfer lifetime and closed readers passed");
}
