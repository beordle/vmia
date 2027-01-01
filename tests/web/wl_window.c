/* A Wayland client written against the wire protocol alone, with no libwayland, for the page's
 * desktop check (tests/web/page.mjs): one xdg toplevel of 240x160 in blue. A button pressed on
 * it turns it green; each pointer button and key it is given is printed on stdout
 * ("wl_window: button 272", "wl_window: key 30", "wl_window: released 30"); Escape ends it.
 *
 * `wl_window input` also takes text (text-input-v3, its caret at 20,30), has the clipboard and asks for the
 * pointer, and prints what comes: "preedit TEXT", "text TEXT" (its
 * first 60 bytes, and how many came in all); C copies COPIED, V pastes ("pasted BYTES
 * bytes: TEXT", its first 60); L locks the pointer and U lets go of it ("locked", "unlocked", "relative
 * DX DY", "motion").
 *
 * Built static by tests/web/run.sh: zig cc -target x86_64-linux-musl -static. */
#define _GNU_SOURCE
#include <errno.h>
#include <signal.h>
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
    TEXT_MANAGER, TEXT, DATA_MANAGER, DATA_DEVICE, CONSTRAINTS, RELATIVE_MANAGER, RELATIVE,
    FIRST_OF_MANY, /* sources and locks, one after another */
};
#define COPIED "从窗口里复制"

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
static int given = -1; /* the descriptor that came last */

/* Reads more of the stream; of the descriptors that come with it (the keymap, a pipe) the last is kept. */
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
            if (given >= 0) close(given);
            given = fd;
        }
    }
}

struct Globals { uint32_t compositor, shm, wm_base, seat, seat_version, text, data, constraints, relative; };

static int synced, configured, shown, done;
static uint32_t buffer_now = BUFFER_BLUE;
static int input;                 /* `wl_window input` */
static uint32_t next_id = FIRST_OF_MANY, lock, offer, serial;

/* What the selection holds, read to its end. */
static void paste(void)
{
    static char text[1 << 21];
    size_t bytes = 0;
    int ends[2];
    if (!offer) { say("wl_window: nothing to paste\n"); return; }
    if (pipe(ends) < 0) fail("pipe");
    size_t at = start(offer, 1); /* wl_data_offer.receive, with the pipe */
    put_string("text/plain;charset=utf-8");
    finish(at);
    flush(ends[1]);
    close(ends[1]);
    for (ssize_t got; bytes < sizeof text - 1 && (got = read(ends[0], text + bytes, sizeof text - 1 - bytes)) > 0;)
        bytes += (size_t)got;
    close(ends[0]);
    say("wl_window: pasted %zu bytes: %.60s\n", bytes, text);
}

static void copy(void)
{
    uint32_t source = next_id++;
    request(DATA_MANAGER, 0, 1, source);
    size_t at = start(source, 0); /* wl_data_source.offer */
    put_string("text/plain;charset=utf-8");
    finish(at);
    request(DATA_DEVICE, 1, 2, source, serial); /* set_selection */
}

static void on_input(uint32_t object, uint32_t opcode, const uint32_t *body)
{
    if (object == TEXT && opcode == 0) { /* enter: enable, set_cursor_rectangle, commit */
        request(TEXT, 1, 0);
        request(TEXT, 6, 4, 20, 30, 1, 16);
        request(TEXT, 7, 0);
    } else if (object == TEXT && opcode == 1) { /* leave */
        request(TEXT, 2, 0);
        request(TEXT, 7, 0);
    } else if (object == TEXT && (opcode == 2 || opcode == 3)) {
        static size_t all;
        const char *text = body[0] ? (const char *)&body[1] : "";
        if (opcode == 2) { say("wl_window: preedit %.60s\n", text); return; }
        all += strlen(text);
        say("wl_window: text %.60s; %zu in all%s\n", text, all, (*text & 0xc0) == 0x80 ? ", cut in a character" : "");
    } else if (object == DATA_DEVICE && opcode == 5) { /* selection */
        offer = body[0];
    } else if (object == RELATIVE) {
        say("wl_window: relative %d %d\n", (int32_t)body[2] / 256, (int32_t)body[3] / 256);
    } else if (object && object == lock) {
        say("wl_window: %s\n", opcode == 0 ? "locked" : "unlocked");
    } else if (object >= FIRST_OF_MANY && object < next_id && opcode == 1 && given >= 0) { /* wl_data_source.send */
        if (write(given, COPIED, strlen(COPIED)) < 0) fail("write");
        close(given), given = -1;
    }
}

static void on_input_key(uint32_t key)
{
    if (key == 46) copy();
    else if (key == 47) paste();
    else if (key == 38 && !lock) request(CONSTRAINTS, 1, 5, lock = next_id++, SURFACE, POINTER, 0, 2); /* persistent */
    else if (key == 22 && lock) request(lock, 0, 0), lock = 0;
}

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
            else if (!strcmp(interface, "zwp_text_input_manager_v3")) globals->text = body[0];
            else if (!strcmp(interface, "wl_data_device_manager")) globals->data = body[0];
            else if (!strcmp(interface, "zwp_pointer_constraints_v1")) globals->constraints = body[0];
            else if (!strcmp(interface, "zwp_relative_pointer_manager_v1")) globals->relative = body[0];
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
        } else if (opcode == 2 && input) {
            say("wl_window: motion\n");
        }
        break;
    case KEYBOARD:
        if (opcode == 3 && body[3] == 1) { /* key, pressed */
            say("wl_window: key %u\n", body[2]);
            serial = body[0];
            if (input) on_input_key(body[2]);
            if (body[2] == KEY_ESC) done = 1;
        } else if (opcode == 3) {
            say("wl_window: released %u\n", body[2]);
        }
        break;
    default:
        if (input) on_input(object, opcode, body);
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

int main(int argc, char **argv)
{
    input = argc > 1 && !strcmp(argv[1], "input");
    signal(SIGPIPE, SIG_IGN);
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
    if (input) {
        if (!globals.text || !globals.data || !globals.constraints || !globals.relative) errno = ENOENT, fail("input's globals");
        bind_global(globals.text, "zwp_text_input_manager_v3", 1, TEXT_MANAGER);
        request(TEXT_MANAGER, 1, 2, TEXT, SEAT);
        bind_global(globals.data, "wl_data_device_manager", 3, DATA_MANAGER);
        request(DATA_MANAGER, 1, 2, DATA_DEVICE, SEAT);
        bind_global(globals.constraints, "zwp_pointer_constraints_v1", 1, CONSTRAINTS);
        bind_global(globals.relative, "zwp_relative_pointer_manager_v1", 1, RELATIVE_MANAGER);
        request(RELATIVE_MANAGER, 1, 2, RELATIVE, POINTER);
    }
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
