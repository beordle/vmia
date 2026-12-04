#include "../../runtime/legacy/gui/wayland/wayland.c"

#include <assert.h>

typedef struct {
    void (*complete[4])(void *);
    void *read[4];
    const uint8_t *pixels[4];
    unsigned count;
} FrameReads;

static void queue_frame(void *ctx, uint32_t window, HostWindowFrame frame, const HostSurfaceTree *tree,
                        void (*complete)(void *), void *read) {
    FrameReads *frames = ctx;
    assert(window == 1 && !tree && frames->count < 4);
    unsigned i = frames->count++;
    frames->complete[i] = complete;
    frames->read[i] = read;
    frames->pixels[i] = frame.pixels;
}

static void drain_frames(void *ctx) {
    (void)ctx;
}

static int retired_surface(void *ctx, uint64_t token, HostNativeSurface *surface) {
    (void)ctx; (void)surface;
    assert(token == 1);
    return -1;
}

static void expect_release(int fd, uint32_t id) {
    uint32_t event[2] = {0};
    ssize_t read = recv(fd, event, sizeof(event), MSG_DONTWAIT);
    if (id) {
        assert(read == sizeof(event));
        assert(event[0] == id && event[1] == (8u << 16));
    } else {
        assert(read == -1 && (errno == EAGAIN || errno == EWOULDBLOCK));
    }
}

static void commit_frame(WlClient *client, WlSurface *surface, uint32_t id) {
    WlBuffer *buffer = surface_buffer(client, id);
    present_window_frame(client, surface, buffer, (HostWindowFrame){.pixels = buffer_pixels(buffer)}, NULL);
    send_buffer_release(client, buffer);
    assert(client->out_len == 0);
}

int main(void) {
    FrameReads frames = {0};
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    WlClient *client = calloc(1, sizeof(*client));
    assert(comp && client);
    assert(pthread_mutex_init(&comp->ev_lock, NULL) == 0);
    assert(pipe(comp->wake_pipe) == 0);
    comp->hal = (HostDisplayHal){.ctx = &frames, .win_queue_frame = queue_frame, .drain_frames = drain_frames};
    client->comp = comp;
    int sockets[2];
    assert(socketpair(AF_UNIX, SOCK_STREAM, 0, sockets) == 0);
    client->fd = sockets[0];
    WlSurface surface = {.win_id = 1};

    FILE *file = tmpfile();
    assert(file);
    int fd = dup(fileno(file));
    fclose(file);
    assert(fd >= 0 && ftruncate(fd, 8192) == 0 && pwrite(fd, "x", 1, 0) == 1);
    WlShmPool *pool = calloc(1, sizeof(*pool));
    assert(pool);
    *pool = (WlShmPool){.fd = fd, .mapping = shm_mapping_create(fd, 4096), .refcount = 1};
    assert(pool->mapping && obj_add(client, 3, OBJ_SHM_POOL, 1, pool));
    uint32_t params[] = {4, 0, 1, 1, 4, 0};
    handle_request(client, 3, 0, (const uint8_t *)params, sizeof(params));

    // Two frames borrow the same wl_buffer. Completion of one cannot release it.
    commit_frame(client, &surface, 4);
    commit_frame(client, &surface, 4);
    WlShmMapping *before = pool->mapping;
    int32_t grown = 8192;
    handle_request(client, 3, 2, (const uint8_t *)&grown, sizeof(grown));
    assert(pool->mapping != before && before->refcount == 2);
    frames.complete[0](frames.read[0]);
    drain_frame_reads(comp);
    expect_release(sockets[1], 0);
    assert(before->refcount == 1 && frames.pixels[1][0] == 'x');
    frames.complete[1](frames.read[1]);
    drain_frame_reads(comp);
    expect_release(sockets[1], 4);

    // A buffer destroyed during a read cannot release a new object with its ID.
    commit_frame(client, &surface, 4);
    handle_request(client, 4, 0, (const uint8_t *)params, 0);
    client_flush(client);
    uint32_t deleted[3];
    assert(recv(sockets[1], deleted, sizeof(deleted), MSG_DONTWAIT) == sizeof(deleted));
    assert(deleted[0] == 1 && deleted[1] == ((12u << 16) | 1u) && deleted[2] == 4);
    handle_request(client, 3, 0, (const uint8_t *)params, sizeof(params));
    frames.complete[2](frames.read[2]);
    drain_frame_reads(comp);
    expect_release(sockets[1], 0);

    // A native token queued before GPU removal keeps its Wayland object but
    // never presents a frame or disconnects the window's client.
    comp->hal.take_native_surface = retired_surface;
    assert(obj_add(client, 5, OBJ_VMIA_IOSURFACE, 1, NULL));
    uint32_t native[] = {6, 0, 1};
    handle_request(client, 5, 0, (const uint8_t *)native, sizeof(native));
    assert(!client->dead && surface_buffer(client, 6));
    surface.has_pending_buffer = 1;
    surface.pending_buffer_id = 6;
    surface_commit(client, &surface);
    client_flush(client);
    assert(frames.count == 3 && !client->dead);
    expect_release(sockets[1], 6);

    commit_frame(client, &surface, 4);
    client_destroy(client);
    assert(frames.pixels[3][0] == 'x');
    frames.complete[3](frames.read[3]);
    drain_frame_reads(comp);

    close(sockets[1]);
    close(comp->wake_pipe[0]);
    close(comp->wake_pipe[1]);
    pthread_mutex_destroy(&comp->ev_lock);
    free(comp);
    puts("Wayland frame reads preserve buffer lifetime and drop retired native frames");
}
