/* A Wayland client written against the wire protocol alone, with no libwayland, for the page's
 * desktop check (tests/web/page.mjs): one xdg toplevel of 240x160 in blue. A button pressed on
 * it turns it green; each pointer button and key it is given is printed on stdout
 * ("wl_window: button 272", "wl_window: key 30", "wl_window: released 30"); Escape ends it.
 *
 * Built static by tests/web/run.sh: zig cc -target x86_64-linux-musl -static. */
#define _GNU_SOURCE
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>

enum { WIDTH = 240, HEIGHT = 160, STRIDE = WIDTH * 4 };
enum { BLUE = 0xff2060c0u, GREEN = 0xff20c060u };
enum { FORMAT_XRGB8888 = 1, KEY_ESC = 1 };

/* Object ids this client makes, in the order it makes them. */
enum {
    DISPLAY = 1, REGISTRY, SYNC, COMPOSITOR, SHM, WM_BASE, SEAT,
    SURFACE, XDG_SURFACE, TOPLEVEL, POOL, BUFFER_BLUE, BUFFER_GREEN, POINTER, KEYBOARD,
};

static int server;
static uint32_t out[256];
static size_t out_words;

static void fail(const char *what)
{
    fprintf(stderr, "wl_window: %s: %s\n", what, strerror(errno));
    exit(1);
}

static void say(const char *format, ...)
{
    char line[128];
    va_list arguments;
    va_start(arguments, format);
    int length = vsnprintf(line, sizeof line, format, arguments);
    va_end(arguments);
    if (length > 0 && write(1, line, (size_t)length) < 0) exit(1);
}

/* ---- Requests ---------------------------------------------------------------------------------- */

static size_t start(uint32_t object, uint32_t opcode)
{
    size_t at = out_words;
    out[out_words++] = object;
    out[out_words++] = opcode;
    return at;
}

static void put(uint32_t word) { out[out_words++] = word; }

static void put_string(const char *text)
{
    uint32_t length = (uint32_t)strlen(text) + 1;
    put(length);
    memset(&out[out_words], 0, (length + 3) & ~3u);
    memcpy(&out[out_words], text, length);
    out_words += (length + 3) / 4;
}

static void finish(size_t at) { out[at + 1] |= (uint32_t)((out_words - at) * 4) << 16; }

/* Sends what is queued; with fd >= 0, that descriptor goes with it. */
static void flush(int fd)
{
    struct iovec data = {out, out_words * 4};
    union { struct cmsghdr header; char room[CMSG_SPACE(sizeof(int))]; } control;
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1};
    if (fd >= 0) {
        memset(&control, 0, sizeof control);
        message.msg_control = control.room;
        message.msg_controllen = sizeof control.room;
        struct cmsghdr *header = CMSG_FIRSTHDR(&message);
        header->cmsg_level = SOL_SOCKET;
        header->cmsg_type = SCM_RIGHTS;
        header->cmsg_len = CMSG_LEN(sizeof(int));
        memcpy(CMSG_DATA(header), &fd, sizeof fd);
    }
    if (sendmsg(server, &message, MSG_NOSIGNAL) != (ssize_t)(out_words * 4)) fail("sendmsg");
    out_words = 0;
}

static void request(uint32_t object, uint32_t opcode, int count, ...)
{
    size_t at = start(object, opcode);
    va_list arguments;
    va_start(arguments, count);
    for (int i = 0; i < count; ++i) put(va_arg(arguments, uint32_t));
    va_end(arguments);
    finish(at);
}

static void bind_global(uint32_t name, const char *interface, uint32_t version, uint32_t id)
{
    size_t at = start(REGISTRY, 0);
    put(name);
    put_string(interface);
    put(version);
    put(id);
    finish(at);
}

static void show(uint32_t buffer)
{
    request(SURFACE, 1, 3, buffer, 0, 0);          /* wl_surface.attach */
    request(SURFACE, 2, 4, 0, 0, WIDTH, HEIGHT);   /* wl_surface.damage */
    request(SURFACE, 6, 0);                        /* wl_surface.commit */
}

/* ---- Events ------------------------------------------------------------------------------------ */

static uint8_t in[65536];
static size_t in_bytes;

/* Reads more of the stream; descriptors that come with it (the keymap) are closed. */
static void receive(void)
{
    struct iovec data = {in + in_bytes, sizeof in - in_bytes};
    union { struct cmsghdr header; char room[CMSG_SPACE(sizeof(int) * 28)]; } control;
    struct msghdr message = {.msg_iov = &data, .msg_iovlen = 1,
                             .msg_control = control.room, .msg_controllen = sizeof control.room};
    ssize_t got = recvmsg(server, &message, MSG_CMSG_CLOEXEC);
    if (got <= 0) {
        if (got == 0) errno = ECONNRESET;
        fail("recvmsg");
    }
    in_bytes += (size_t)got;
    for (struct cmsghdr *header = CMSG_FIRSTHDR(&message); header;
         header = CMSG_NXTHDR(&message, header)) {
        if (header->cmsg_level != SOL_SOCKET || header->cmsg_type != SCM_RIGHTS) continue;
        size_t count = (header->cmsg_len - CMSG_LEN(0)) / sizeof(int);
        for (size_t i = 0; i < count; ++i) {
            int fd;
            memcpy(&fd, CMSG_DATA(header) + i * sizeof fd, sizeof fd);
            close(fd);
        }
    }
}

struct Globals { uint32_t compositor, shm, wm_base, seat, seat_version; };

static int synced, configured, shown, done;
static uint32_t buffer_now = BUFFER_BLUE;

static void on_event(uint32_t object, uint32_t opcode, const uint32_t *body, size_t words,
                     struct Globals *globals)
{
    switch (object) {
    case DISPLAY:
        if (opcode == 0) { /* error */
            fprintf(stderr, "wl_window: protocol error %u on object %u\n",
                    words > 1 ? body[1] : 0, words > 0 ? body[0] : 0);
            exit(1);
        }
        break;
    case REGISTRY:
        if (opcode == 0 && words >= 3) { /* global: name, interface, version */
            const char *interface = (const char *)&body[2];
            uint32_t version = body[2 + (body[1] + 3) / 4];
            if (!strcmp(interface, "wl_compositor")) globals->compositor = body[0];
            else if (!strcmp(interface, "wl_shm")) globals->shm = body[0];
            else if (!strcmp(interface, "xdg_wm_base")) globals->wm_base = body[0];
            else if (!strcmp(interface, "wl_seat")) globals->seat = body[0], globals->seat_version = version;
        }
        break;
    case SYNC:
        synced = 1;
        break;
    case WM_BASE:
        if (opcode == 0) request(WM_BASE, 3, 1, body[0]); /* ping: pong */
        break;
    case XDG_SURFACE:
        if (opcode == 0) { /* configure: ack, then the first frame */
            request(XDG_SURFACE, 4, 1, body[0]);
            if (!configured) show(buffer_now), shown = 1;
            configured = 1;
        }
        break;
    case TOPLEVEL:
        if (opcode == 1) done = 1; /* close */
        break;
    case POINTER:
        if (opcode == 3 && body[3] == 1) { /* button, pressed */
            say("wl_window: button %u\n", body[2]);
            buffer_now = buffer_now == BUFFER_BLUE ? BUFFER_GREEN : BUFFER_BLUE;
            show(buffer_now);
        }
        break;
    case KEYBOARD:
        if (opcode == 3 && body[3] == 1) { /* key, pressed */
            say("wl_window: key %u\n", body[2]);
            if (body[2] == KEY_ESC) done = 1;
        } else if (opcode == 3) {
            say("wl_window: released %u\n", body[2]);
        }
        break;
    }
}

/* Handles every whole message read so far. */
static void dispatch(struct Globals *globals)
{
    size_t at = 0;
    while (in_bytes - at >= 8) {
        uint32_t header[2];
        memcpy(header, in + at, sizeof header);
        size_t size = header[1] >> 16;
        if (size < 8) { errno = EPROTO; fail("event"); }
        if (in_bytes - at < size) break;
        uint32_t body[(sizeof in) / 4];
        memcpy(body, in + at + 8, size - 8);
        on_event(header[0], header[1] & 0xffff, body, (size - 8) / 4, globals);
        at += size;
    }
    memmove(in, in + at, in_bytes - at);
    in_bytes -= at;
}

static void roundtrip(struct Globals *globals)
{
    synced = 0;
    request(DISPLAY, 0, 1, SYNC); /* wl_display.sync */
    flush(-1);
    while (!synced) receive(), dispatch(globals);
}

int main(void)
{
    const char *runtime = getenv("XDG_RUNTIME_DIR"), *display = getenv("WAYLAND_DISPLAY");
    if (!display) display = "wayland-0";
    struct sockaddr_un address = {.sun_family = AF_UNIX};
    if (display[0] == '/') snprintf(address.sun_path, sizeof address.sun_path, "%s", display);
    else snprintf(address.sun_path, sizeof address.sun_path, "%s/%s", runtime ? runtime : "/tmp", display);
    server = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (server < 0) fail("socket");
    if (connect(server, (struct sockaddr *)&address, sizeof address) < 0) fail(address.sun_path);

    struct Globals globals = {0};
    request(DISPLAY, 1, 1, REGISTRY); /* wl_display.get_registry */
    roundtrip(&globals);
    if (!globals.compositor || !globals.shm || !globals.wm_base || !globals.seat) {
        errno = ENOENT;
        fail("globals");
    }
    bind_global(globals.compositor, "wl_compositor", 4, COMPOSITOR);
    bind_global(globals.shm, "wl_shm", 1, SHM);
    bind_global(globals.wm_base, "xdg_wm_base", 1, WM_BASE);
    bind_global(globals.seat, "wl_seat", globals.seat_version < 5 ? globals.seat_version : 5, SEAT);

    /* Two buffers in one pool: blue, then green. */
    size_t size = (size_t)STRIDE * HEIGHT * 2;
    int memory = memfd_create("wl_window", MFD_CLOEXEC);
    if (memory < 0 || ftruncate(memory, (off_t)size) < 0) fail("memfd");
    uint32_t *pixels = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_SHARED, memory, 0);
    if (pixels == MAP_FAILED) fail("mmap");
    for (size_t i = 0; i < (size_t)WIDTH * HEIGHT; ++i) {
        pixels[i] = BLUE;
        pixels[(size_t)WIDTH * HEIGHT + i] = GREEN;
    }
    request(SHM, 0, 2, POOL, (uint32_t)size); /* wl_shm.create_pool, with the fd */
    flush(memory);
    close(memory);
    request(POOL, 0, 6, BUFFER_BLUE, 0, WIDTH, HEIGHT, STRIDE, FORMAT_XRGB8888);
    request(POOL, 0, 6, BUFFER_GREEN, STRIDE * HEIGHT, WIDTH, HEIGHT, STRIDE, FORMAT_XRGB8888);

    request(COMPOSITOR, 0, 1, SURFACE);                    /* wl_compositor.create_surface */
    request(WM_BASE, 2, 2, XDG_SURFACE, SURFACE);           /* xdg_wm_base.get_xdg_surface */
    request(XDG_SURFACE, 1, 1, TOPLEVEL);                   /* xdg_surface.get_toplevel */
    size_t at = start(TOPLEVEL, 2);                         /* xdg_toplevel.set_title */
    put_string("wl_window");
    finish(at);
    request(SEAT, 0, 1, POINTER);                           /* wl_seat.get_pointer */
    request(SEAT, 1, 1, KEYBOARD);                          /* wl_seat.get_keyboard */
    request(SURFACE, 6, 0);                                 /* the first commit, with no buffer */
    flush(-1);

    while (!shown) receive(), dispatch(&globals), flush(-1);
    roundtrip(&globals);
    say("wl_window: shown\n");
    while (!done) {
        receive();
        dispatch(&globals);
        if (out_words) flush(-1);
    }
    say("wl_window: done\n");
    return 0;
}
