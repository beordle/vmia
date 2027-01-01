// What the host and the clients of the compositor (display/wayland.h) tell each other of text input, the
// clipboard, the pointer's lock and the cursor. The clients are this file's: their sockets, and pipes of
// 4 KiB, are memory, and what the display is asked is written down.
#include "display/wayland.c" // NOLINT(bugprone-suspicious-include): its tags and limits are what is tested

#include "check.h"

#include <stdarg.h>

// ---- Files: a pipe's two ends, a pool of pixels, and the clients' connections --------------------

enum { CONNS = 4, POOL = 90, PIPES = 100, PIPE_COUNT = 32, PIPE_SIZE = 4096 };

typedef struct {
    unsigned char bytes[PIPE_SIZE];
    size_t used;
    int readers, writers;
} Pipe;

typedef struct {
    unsigned char in[1 << 16], out[1 << 20]; // to the compositor, and from it
    size_t in_size, out_size;
    int64_t in_files[8], out_files[16];
    size_t in_file_count, out_file_count, files_seen;
    int closed;
    uint32_t offer; // the last one it was told of
    char log[4096]; // what it was told (client_log)
    char *text;     // and committed of an input method
    size_t text_size;
    int pieces;
} Conn;

static Pipe pipes[PIPE_COUNT];
static Conn conns[CONNS];
static unsigned char pixels[4096];

static int *pipe_refs(int64_t file) {
    Pipe *pipe = &pipes[(file - PIPES) / 2];
    return (file - PIPES) % 2 ? &pipe->writers : &pipe->readers;
}
static int64_t test_receive(void *ctx, int64_t conn, void *buffer, size_t length, int64_t *files, size_t capacity,
                            size_t *count) {
    (void)ctx;
    Conn *c = &conns[conn];
    size_t size = c->in_size < length ? c->in_size : length;
    *count = 0;
    while (*count < c->in_file_count && *count < capacity) files[*count] = c->in_files[*count], ++*count;
    c->in_file_count = 0;
    if (!size) return c->closed ? 0 : WAYLAND_IO_AGAIN;
    memcpy(buffer, c->in, size);
    memmove(c->in, c->in + size, c->in_size - size);
    c->in_size -= size;
    return (int64_t)size;
}
static int64_t test_send(void *ctx, int64_t conn, const void *buffer, size_t length, const int64_t *files,
                         size_t count) {
    (void)ctx;
    Conn *c = &conns[conn];
    if (length > sizeof(c->out) - c->out_size) return WAYLAND_IO_AGAIN;
    memcpy(c->out + c->out_size, buffer, length);
    c->out_size += length;
    for (size_t i = 0; i < count; ++i) {
        c->out_files[c->out_file_count++] = files[i];
        if (files[i] >= PIPES) ++*pipe_refs(files[i]);
    }
    return (int64_t)length;
}
static void test_close(void *ctx, int64_t file) {
    (void)ctx;
    if (file >= PIPES) --*pipe_refs(file);
}
static const void *test_map(void *ctx, int64_t file, size_t size) {
    (void)ctx;
    return file == POOL && size <= sizeof(pixels) ? pixels : NULL;
}
static void test_unmap(void *ctx, const void *view, size_t size) { (void)ctx, (void)view, (void)size; }
static int64_t test_memory_file(void *ctx, const void *bytes, size_t size) {
    return (void)ctx, (void)bytes, (void)size, POOL + 1;
}
static int test_pipe(void *ctx, int64_t ends[2]) {
    (void)ctx;
    for (int i = 0; i < PIPE_COUNT; ++i) {
        if (pipes[i].readers || pipes[i].writers) continue;
        pipes[i] = (Pipe){.readers = 1, .writers = 1};
        ends[0] = PIPES + 2 * i;
        ends[1] = PIPES + 2 * i + 1;
        return 0;
    }
    return -1;
}
static int64_t test_read(void *ctx, int64_t file, void *buffer, size_t length) {
    (void)ctx;
    Pipe *pipe = &pipes[(file - PIPES) / 2];
    size_t size = pipe->used < length ? pipe->used : length;
    if (!size) return pipe->writers ? WAYLAND_IO_AGAIN : 0;
    memcpy(buffer, pipe->bytes, size);
    memmove(pipe->bytes, pipe->bytes + size, pipe->used - size);
    pipe->used -= size;
    return (int64_t)size;
}
static int64_t test_write(void *ctx, int64_t file, const void *buffer, size_t length) {
    (void)ctx;
    Pipe *pipe = &pipes[(file - PIPES) / 2];
    size_t size = PIPE_SIZE - pipe->used < length ? PIPE_SIZE - pipe->used : length;
    if (!pipe->readers) return -1;
    if (!size) return WAYLAND_IO_AGAIN;
    memcpy(pipe->bytes + pipe->used, buffer, size);
    pipe->used += size;
    return (int64_t)size;
}
static const WaylandIo io = {
    .receive = test_receive, .send = test_send, .close = test_close, .map = test_map, .unmap = test_unmap,
    .memory_file = test_memory_file, .pipe = test_pipe, .read = test_read, .write = test_write,
};

// ---- The display ---------------------------------------------------------------------------------

static char told[4096]; // what it was asked
static struct {
    char *bytes;
    size_t size;
    int png;
} clip;

static void note(char *log, size_t size, const char *format, ...) {
    va_list args;
    size_t used = strlen(log);
    va_start(args, format);
    vsnprintf(log + used, size - used, format, args);
    va_end(args);
}
#define TOLD(...) note(told, sizeof(told), __VA_ARGS__)

static int win_create(void *ctx, uint32_t id, int32_t width, int32_t height, const char *title, int borderless,
                      HostPopupPlacement popup, HostWindowPolicy policy) {
    (void)ctx, (void)width, (void)height, (void)title, (void)borderless, (void)popup, (void)policy;
    TOLD("window %u;", id);
    return 0;
}
static void win_destroy(void *ctx, uint32_t id) { (void)ctx, (void)id; }
static void win_present(void *ctx, uint32_t id, const void *bytes, int32_t width, int32_t height, int32_t stride,
                        int32_t scale, int alpha) {
    (void)ctx, (void)id, (void)bytes, (void)width, (void)height, (void)stride, (void)scale, (void)alpha;
}
static void win_text(void *ctx, uint32_t id, int enabled, uint32_t hint, uint32_t purpose) {
    (void)ctx;
    TOLD("text %u %d %u %u;", id, enabled, hint, purpose);
}
static void win_caret(void *ctx, uint32_t id, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)ctx;
    TOLD("caret %u %d %d %d %d;", id, x, y, w, h);
}
static void win_cursor(void *ctx, uint32_t id, uint32_t shape) { (void)ctx, TOLD("cursor %u %u;", id, shape); }
static void win_lock(void *ctx, uint32_t id, int locked) { (void)ctx, TOLD("lock %u %d;", id, locked); }
static void clip_set(const void *bytes, size_t size, int png) {
    free(clip.bytes);
    clip.bytes = malloc(size + 1);
    memcpy(clip.bytes, bytes, size);
    clip.size = size, clip.png = png;
}
static void clip_set_text(void *ctx, const char *text, size_t size) {
    (void)ctx;
    clip_set(text, size, 0);
    TOLD("copied %zu;", size);
}
static void clip_set_mime(void *ctx, const char *mime, const void *bytes, size_t size) {
    (void)ctx;
    clip_set(bytes, size, 1);
    TOLD("copied %s %zu;", mime, size);
}
static void *clip_get(int png, size_t *size) {
    *size = clip.bytes && clip.png == png ? clip.size : 0;
    return *size ? memcpy(malloc(*size), clip.bytes, *size) : NULL;
}
static char *clip_get_text(void *ctx, size_t *size) { return (void)ctx, clip_get(0, size); }
static void *clip_get_mime(void *ctx, const char *mime, size_t *size) { return (void)ctx, (void)mime, clip_get(1, size); }

static const HostDisplayHal hal = {
    .win_create = win_create, .win_destroy = win_destroy, .win_present_argb = win_present,
    .win_set_text_input = win_text, .win_set_ime_cursor_rect = win_caret, .win_set_cursor_shape = win_cursor,
    .win_set_pointer_lock = win_lock, .clipboard_set_text = clip_set_text, .clipboard_get_text = clip_get_text,
    .clipboard_set_mime = clip_set_mime, .clipboard_get_mime = clip_get_mime,
};

static WaylandCompositor *comp;
static HostDisplayCallbacks host;

static void turn(void) {
    for (int i = 0; i < 4; ++i) wayland_compositor_dispatch(comp);
}

static int is_told(const char *expected) {
    turn();
    int same = !strcmp(told, expected);
    if (!same) fprintf(stderr, "the display was asked '%s', not '%s'\n", told, expected);
    told[0] = 0;
    return same;
}

// ---- Clients -------------------------------------------------------------------------------------

// The objects of each, by their ids.
enum {
    REGISTRY = 2, COMPOSITOR, WM_BASE, SEAT, DATA_MGR, TEXT_MGR, CONSTRAINTS, RELATIVE_MGR, PRIMARY_MGR, SHM, SHAPES,
    SURFACE = 20, XDG_SURFACE, TOPLEVEL, POOL_OBJECT, BUFFER, CURSOR,
    POINTER = 30, KEYBOARD, DATA_DEVICE, PRIMARY_DEVICE, TEXT, TEXT_2, RELATIVE, SHAPE,
    SOURCE = 40, SOURCE_2, PRIMARY_SOURCE = 45,
    LOCK = 50,
};

// `signature`: u a number, s a string, f a file (beside the message).
static void ask(int conn, uint32_t object, uint16_t opcode, const char *signature, ...) {
    Conn *c = &conns[conn];
    WlMsg m;
    va_list args;
    msg_begin(&m, object, opcode);
    va_start(args, signature);
    for (const char *p = signature; *p; ++p) {
        if (*p == 'u') msg_u32(&m, va_arg(args, uint32_t));
        else if (*p == 's') msg_str(&m, va_arg(args, const char *));
        else c->in_files[c->in_file_count++] = va_arg(args, int64_t);
    }
    va_end(args);
    msg_finish(&m);
    memcpy(c->in + c->in_size, m.data, m.len);
    c->in_size += m.len;
    if (c->in_file_count) turn(); // a file goes with its message
}

// What the events that matter here are called, and what of them is written down: u a number, o an offer, s a
// string, t one that may be none, i a signed number, x a number that is not told, f a file, and the rest is not.
static const struct {
    uint32_t object;
    int opcode;
    const char *name, *signature;
} events[] = {
    {1, 0, "ERROR", ""},
    {POINTER, 0, "pointer", "xu"}, {POINTER, 2, "motion", ""},
    {KEYBOARD, 0, NULL, "f"}, {KEYBOARD, 1, "keys", "xu"}, {KEYBOARD, 2, "no-keys", "xu"}, {KEYBOARD, 3, "key", "xxuu"},
    {DATA_DEVICE, 0, "offer", "o"}, {DATA_DEVICE, 5, "selection", "o"}, {DATA_DEVICE, 4, "drop", ""},
    {PRIMARY_DEVICE, 0, "primary-offer", "o"}, {PRIMARY_DEVICE, 1, "primary", "o"},
    {TEXT, 0, "text", "u"}, {TEXT, 1, "no-text", "u"}, {TEXT, 2, "preedit", "tii"}, {TEXT, 3, "commit", "c"},
    {TEXT, 5, "done", "u"}, {TEXT_2, 0, "text2", "u"}, {TEXT_2, 1, "no-text2", "u"}, {TEXT_2, 3, "commit2", "c"},
    {RELATIVE, 0, "relative", "xxii"},
    {SOURCE, 1, "send", "sf"}, {SOURCE, 2, "cancelled", ""}, {SOURCE_2, 1, "send2", "sf"}, {SOURCE_2, 2, "cancelled2", ""},
    {PRIMARY_SOURCE, 0, "primary-send", "sf"}, {PRIMARY_SOURCE, 1, "primary-cancelled", ""},
    {LOCK, 0, "locked", ""}, {LOCK, 1, "unlocked", ""},
};

static int64_t file_sent = -1; // the last that came with an event
static void *grown(void *bytes, size_t size) {
    void *more = realloc(bytes, size);
    if (!more) abort();
    return more;
}

static int whole_utf8(const unsigned char *p, size_t size) {
    for (size_t i = 0; i < size;) {
        size_t length = p[i] < 0x80 ? 1 : p[i] >> 5 == 6 ? 2 : p[i] >> 4 == 14 ? 3 : p[i] >> 3 == 30 ? 4 : 0;
        if (!length || length > size - i) return 0;
        for (size_t k = 1; k < length; ++k)
            if (p[i + k] >> 6 != 2) return 0;
        i += length;
    }
    return 1;
}

static void hear(Conn *c, uint32_t object, int opcode, const unsigned char *p, size_t size) {
    const char *name = NULL, *signature = "";
    if (object >= 0xff000000u && opcode == 0) name = "kind", signature = "s";
    for (size_t i = 0; i < sizeof(events) / sizeof(events[0]); ++i)
        if (events[i].object == object && events[i].opcode == opcode) name = events[i].name, signature = events[i].signature;
    if (name) note(c->log, sizeof(c->log), "%s%s", c->log[0] ? " " : "", name);
    const unsigned char *end = p + size;
    for (; *signature; ++signature) {
        uint32_t value = 0;
        if (*signature == 'f') {
            file_sent = c->out_files[c->files_seen++];
            continue;
        }
        CHECK(end - p >= 4);
        if (end - p < 4) return;
        memcpy(&value, p, 4);
        p += 4;
        if (*signature == 'x') continue;
        if (*signature == 'u') note(c->log, sizeof(c->log), ":%u", value);
        if (*signature == 'i') note(c->log, sizeof(c->log), ":%d", (int)value);
        if (*signature == 'o') {
            if (value) c->offer = value;
            else note(c->log, sizeof(c->log), ":none");
        }
        if (!strchr("stc", *signature) || !value) continue;
        CHECK(p + value <= end && !p[value - 1]);
        if (*signature == 'c') {
            CHECK(whole_utf8(p, value - 1));
            c->text = grown(c->text, c->text_size + value);
            memcpy(c->text + c->text_size, p, value);
            c->text_size += value - 1;
            c->pieces++;
        } else {
            note(c->log, sizeof(c->log), ":%s", (const char *)p);
        }
        p += align4(value);
    }
}

static int hears(int conn, const char *expected) {
    Conn *c = &conns[conn];
    turn();
    for (size_t at = 0; at + 8 <= c->out_size;) {
        uint32_t object, word;
        memcpy(&object, c->out + at, 4);
        memcpy(&word, c->out + at + 4, 4);
        hear(c, object, (int)(word & 0xffff), c->out + at + 8, (word >> 16) - 8);
        at += word >> 16;
    }
    CHECK_EQ(c->files_seen, c->out_file_count);
    c->out_size = c->out_file_count = c->files_seen = 0;
    int same = !strcmp(c->log, expected);
    if (!same) fprintf(stderr, "client %d was told '%s', not '%s'\n", conn, c->log, expected);
    c->log[0] = 0;
    return same;
}

static void forget(void) {
    turn();
    for (int i = 0; i < CONNS; ++i) conns[i].out_size = conns[i].out_file_count = conns[i].log[0] = 0;
    told[0] = 0;
}

static void map_window(int conn) {
    ask(conn, WM_BASE, 2, "uu", XDG_SURFACE, SURFACE);
    ask(conn, XDG_SURFACE, 1, "u", TOPLEVEL);
    ask(conn, SURFACE, 6, "");
    ask(conn, SURFACE, 1, "uuu", BUFFER, 0, 0);
    ask(conn, SURFACE, 6, "");
}

// A client with one of everything, and a surface that is no window yet.
static void connect_client(int conn) {
    static const struct { uint32_t name; const char *interface; uint32_t version, id; } globals[] = {
        {1, "wl_compositor", 4, COMPOSITOR}, {2, "wl_shm", 1, SHM}, {3, "xdg_wm_base", 1, WM_BASE}, {4, "wl_seat", 5, SEAT},
        {7, "wl_data_device_manager", 3, DATA_MGR}, {10, "zwp_text_input_manager_v3", 1, TEXT_MGR},
        {11, "zwp_pointer_constraints_v1", 1, CONSTRAINTS}, {12, "zwp_relative_pointer_manager_v1", 1, RELATIVE_MGR},
        {15, "wp_cursor_shape_manager_v1", 1, SHAPES}, {18, "zwp_primary_selection_device_manager_v1", 1, PRIMARY_MGR},
    };
    CHECK_EQ(wayland_compositor_add_client(comp, conn), 0);
    ask(conn, 1, 1, "u", REGISTRY);
    for (size_t i = 0; i < sizeof(globals) / sizeof(globals[0]); ++i)
        ask(conn, REGISTRY, 0, "usuu", globals[i].name, globals[i].interface, globals[i].version, globals[i].id);
    ask(conn, SEAT, 0, "u", POINTER);
    ask(conn, SEAT, 1, "u", KEYBOARD);
    ask(conn, DATA_MGR, 1, "uu", DATA_DEVICE, SEAT);
    ask(conn, PRIMARY_MGR, 1, "uu", PRIMARY_DEVICE, SEAT);
    ask(conn, TEXT_MGR, 1, "uu", TEXT, SEAT);
    ask(conn, TEXT_MGR, 1, "uu", TEXT_2, SEAT);
    ask(conn, RELATIVE_MGR, 1, "uu", RELATIVE, POINTER);
    ask(conn, SHAPES, 1, "uu", SHAPE, POINTER);
    ask(conn, COMPOSITOR, 0, "u", SURFACE);
    ask(conn, COMPOSITOR, 0, "u", CURSOR);
    ask(conn, SHM, 0, "ufu", POOL_OBJECT, (int64_t)POOL, sizeof(pixels));
    ask(conn, POOL_OBJECT, 0, "uuuuuu", BUFFER, 0, 16, 16, 64, 0);
}

static void start(int clients) {
    memset(conns, 0, sizeof(conns));
    memset(pipes, 0, sizeof(pipes));
    clip.size = 0;
    WaylandOptions options = {0};
    comp = wayland_compositor_new(&hal, &io, &options);
    wayland_compositor_callbacks(comp, &host);
    for (int i = 0; i < clients; ++i) {
        connect_client(i);
        map_window(i);
    }
    forget();
}

static void stop(void) {
    turn();
    wayland_compositor_free(comp);
    for (int i = 0; i < PIPE_COUNT; ++i) CHECK_EQ(pipes[i].readers + pipes[i].writers, 0); // every end was closed
    for (int i = 0; i < CONNS; ++i) free(conns[i].text);
    free(clip.bytes);
    clip.bytes = NULL;
    told[0] = 0;
}

static void source(int conn, uint32_t id, const char *const *kinds) {
    ask(conn, id == PRIMARY_SOURCE ? PRIMARY_MGR : DATA_MGR, 0, "u", id);
    for (; *kinds; ++kinds) ask(conn, id, 0, "s", *kinds);
}

// Reads a pipe to its end, the compositor turning meanwhile, and closes it: what it held.
static char *drain(int64_t file, size_t *size) {
    char *bytes = NULL;
    size_t used = 0;
    for (int empty = 0; empty < 8;) { // or its writer is stuck
        bytes = grown(bytes, used + PIPE_SIZE);
        int64_t n = test_read(NULL, file, bytes + used, 1000);
        if (n == 0) break;
        if (n > 0) used += (size_t)n, empty = 0;
        else ++empty, turn();
    }
    test_close(NULL, file);
    *size = used;
    return bytes;
}

static int drains(int64_t file, const char *expected) {
    size_t size;
    char *bytes = drain(file, &size);
    int same = size == strlen(expected) && !memcmp(bytes, expected, size);
    if (!same) fprintf(stderr, "pasted %zu bytes '%.*s', not '%s'\n", size, (int)size, bytes, expected);
    free(bytes);
    return same;
}

// ---- What is checked -----------------------------------------------------------------------------

#define HOST_TEXT "offer kind:text/plain;charset=utf-8 kind:UTF8_STRING kind:text/plain selection"
#define OWN_KINDS "offer kind:application/x-own;format=7 "
#define ALL_KINDS OWN_KINDS "kind:text/plain;charset=utf-8 kind:text/plain "
#define NO_SELECTIONS "selection:none primary:none "

static void test_text_input(void) {
    start(2);
    host.on_focus(host.ctx, 1, 1);
    CHECK(hears(0, NO_SELECTIONS "keys:20 text:20 text2:20"));
    // Nothing counts until the commit, and a composition needs a field.
    ask(0, TEXT, 1, "");
    ask(0, TEXT, 5, "uu", 2, 8);
    CHECK(is_told(""));
    host.on_ime_commit(host.ctx, 1, "early");
    CHECK(hears(0, ""));
    ask(0, TEXT, 6, "uuuu", 5, 6, 7, 8);
    ask(0, TEXT, 7, "");
    CHECK(is_told("text 1 1 2 8;caret 1 5 6 7 8;"));
    // The caret moves, and goes, and comes back: the field is the same.
    ask(0, TEXT, 6, "uuuu", 9, 6, 7, 8);
    ask(0, TEXT, 7, "");
    ask(0, TEXT, 7, "");
    CHECK(is_told("caret 1 9 6 7 8;"));
    ask(0, TEXT, 6, "uuuu", 0, 0, 0, 0);
    ask(0, TEXT, 7, "");
    CHECK(is_told("caret 1 0 0 0 0;"));
    ask(0, TEXT, 6, "uuuu", 1, 2, 3, 4);
    ask(0, TEXT, 7, "");
    CHECK(is_told("caret 1 1 2 3 4;"));
    // Another field, which says nothing of a caret.
    ask(0, TEXT, 1, "");
    ask(0, TEXT, 7, "");
    CHECK(is_told("text 1 1 0 0;"));
    // Of two text inputs only the one that is enabled is given text, the other not before this one is done.
    ask(0, TEXT_2, 1, "");
    ask(0, TEXT_2, 7, "");
    CHECK(is_told(""));
    host.on_ime_preedit(host.ctx, 1, "ni", 1, 200);
    host.on_ime_commit(host.ctx, 1, "\xe4\xbd\xa0");
    CHECK(hears(0, "preedit:ni:1:2 done:6 preedit:0:0 commit done:6"));
    CHECK(!strcmp(conns[0].text, "\xe4\xbd\xa0"));
    host.on_ime_preedit(host.ctx, 1, "", 0, 0);
    CHECK(hears(0, "preedit:0:0 done:6"));
    ask(0, TEXT, 2, "");
    ask(0, TEXT, 7, "");
    CHECK(is_told("text 1 0 0 0;"));
    ask(0, TEXT_2, 1, "");
    ask(0, TEXT_2, 7, "");
    CHECK(is_told("text 1 1 0 0;"));
    host.on_ime_commit(host.ctx, 1, "b");
    CHECK(hears(0, "commit2"));
    // The keyboard goes to another program's window: by a key alone it does so as by on_focus.
    host.on_key(host.ctx, 2, 30, 1, 0, 0, 0, 0);
    CHECK(hears(0, "no-keys:20 no-text:20 no-text2:20"));
    CHECK(hears(1, NO_SELECTIONS "keys:20 text:20 text2:20 key:30:1"));
    CHECK(is_told("text 1 0 0 0;"));
    host.on_ime_commit(host.ctx, 1, "late");
    ask(0, TEXT_2, 1, ""); // it had not heard yet
    ask(0, TEXT_2, 7, "");
    CHECK(hears(0, ""));
    host.on_focus(host.ctx, 2, 0);
    host.on_focus(host.ctx, 1, 1);
    CHECK(hears(0, NO_SELECTIONS "keys:20 text:20 text2:20"));
    CHECK(is_told(""));
    // A text input that is destroyed takes no text.
    ask(0, TEXT, 1, "");
    ask(0, TEXT, 7, "");
    ask(0, TEXT, 0, "");
    CHECK(is_told("text 1 1 0 0;text 1 0 0 0;"));
    stop();
}

static void test_long_text(void) {
    enum { CHARACTERS = 2000, KEYS = 3000 };
    char text[CHARACTERS * 3 + 1] = "";
    for (int i = 0; i < CHARACTERS; ++i) memcpy(text + 3 * i, "\xe6\xb1\x89", 4);
    start(1);
    host.on_focus(host.ctx, 1, 1);
    ask(0, TEXT, 1, "");
    ask(0, TEXT, 7, "");
    CHECK(is_told("text 1 1 0 0;"));
    forget();
    host.on_ime_commit(host.ctx, 1, text);
    CHECK(hears(0, "preedit:0:0 commit done:1 preedit:0:0 commit done:1"));
    CHECK_EQ(conns[0].pieces, 2);
    CHECK(conns[0].text && !strcmp(conns[0].text, text));
    host.on_ime_preedit(host.ctx, 1, text, 6000, 6000); // what one message takes of it
    turn();
    CHECK(strlen(text) > WL_TEXT_MAX);
    memset(text, 0x80, WL_TEXT_MAX + 1); // no UTF-8: there is no place to cut it, and it has an end still
    text[WL_TEXT_MAX + 1] = 0;
    host.on_ime_commit(host.ctx, 1, text);
    turn();
    CHECK(comp->clients[0] != NULL);
    conns[0].out_size = 0;
    // However many events wait, none is lost: the last release is there.
    for (int i = 0; i < KEYS; ++i) host.on_key(host.ctx, 1, 30 + (uint32_t)(i / 2 % 3), i % 2 == 0, 0, 0, 0, 0);
    turn();
    size_t keys = 0;
    uint32_t last[2] = {0, 1};
    for (size_t at = 0; at + 8 <= conns[0].out_size;) {
        uint32_t head[6];
        memcpy(head, conns[0].out + at, sizeof(head));
        if (head[0] == KEYBOARD && (head[1] & 0xffff) == 3) ++keys, last[0] = head[4], last[1] = head[5];
        at += head[1] >> 16;
    }
    CHECK_EQ(keys, KEYS);
    CHECK_EQ(last[0], 30 + (KEYS - 1) / 2 % 3);
    CHECK_EQ(last[1], 0);
    stop();
}

// What the host copied, and a file it drops.
static void test_host_clipboard(void) {
    enum { LARGE = 1 << 20 };
    start(2);
    host.on_focus(host.ctx, 1, 1);
    CHECK(hears(0, NO_SELECTIONS "keys:20 text:20 text2:20"));
    // The program with the keyboard is told, before the key that pastes; the other when it has the keyboard.
    char *large = malloc(LARGE);
    for (size_t i = 0; i < LARGE; ++i) large[i] = (char)('a' + i % 23);
    clip_set(large, LARGE, 0);
    host.on_clipboard_changed(host.ctx);
    host.on_key(host.ctx, 1, 47, 1, DISPLAY_MOD_CTRL, 0, 0, 0);
    CHECK(hears(0, HOST_TEXT " key:47:1"));
    CHECK(hears(1, ""));
    int64_t ends[2];
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(0, conns[0].offer, 1, "sf", "text/plain", ends[1]);
    size_t size;
    char *pasted = drain(ends[0], &size);
    CHECK_EQ(size, LARGE);
    CHECK(size == LARGE && !memcmp(pasted, large, LARGE));
    free(pasted);
    // Who stops reading ends it.
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(0, conns[0].offer, 1, "sf", "text/plain", ends[1]);
    CHECK(comp->pastes != NULL);
    WaylandWatch watched[8];
    size_t count = wayland_compositor_watched(comp, watched, 8);
    CHECK(count == 3 && watched[0].writing && watched[0].file == ends[1]);
    test_close(NULL, ends[0]);
    turn();
    CHECK(comp->pastes == NULL);
    free(large);
    // A picture in place of it: an offer of before gives nothing.
    uint32_t stale = conns[0].offer;
    clip_set("PNG", 3, 1);
    host.on_clipboard_changed(host.ctx);
    CHECK(hears(0, "offer kind:image/png selection"));
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(0, stale, 1, "sf", "text/plain", ends[1]);
    CHECK(drains(ends[0], ""));
    host.on_focus(host.ctx, 1, 0);
    host.on_focus(host.ctx, 2, 1);
    CHECK(hears(1, "offer kind:image/png selection primary:none keys:20 text:20 text2:20"));
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(1, conns[1].offer, 1, "sf", "image/png", ends[1]);
    CHECK(drains(ends[0], "PNG"));
    // Files dropped on a window.
    forget();
    host.on_drop_files(host.ctx, 2, 1, 2, "file:///a\r\n");
    CHECK(hears(1, "offer kind:text/uri-list kind:text/plain;charset=utf-8 drop"));
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(1, conns[1].offer, 1, "sf", "text/uri-list", ends[1]);
    CHECK(drains(ends[0], "file:///a\r\n"));
    stop();
}

static void test_selection(void) {
    static const char *const kinds[] = {"application/x-own;format=7", "text/plain;charset=utf-8", "text/plain", NULL};
    static const char *const own[] = {"application/x-own;format=7", NULL};
    start(3);
    host.on_focus(host.ctx, 1, 1);
    forget();
    source(0, SOURCE, kinds);
    ask(0, DATA_DEVICE, 1, "uu", SOURCE, 1);
    CHECK(hears(0, ALL_KINDS "selection send:text/plain;charset=utf-8")); // the last for the host
    CHECK_EQ(test_write(NULL, file_sent, "copied", 6), 6);
    test_close(NULL, file_sent);
    CHECK(is_told("copied 6;"));
    // It pastes its own as it pastes anything, and is offered it again when the keyboard comes back.
    int64_t ends[2];
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(0, conns[0].offer, 1, "sf", "text/plain", ends[1]);
    CHECK(hears(0, "send:text/plain"));
    CHECK_EQ(test_write(NULL, file_sent, "copied", 6), 6);
    test_close(NULL, file_sent);
    CHECK(drains(ends[0], "copied"));
    host.on_focus(host.ctx, 1, 0);
    host.on_focus(host.ctx, 1, 1);
    CHECK(hears(0, "no-keys:20 no-text:20 no-text2:20 " ALL_KINDS "selection primary:none keys:20 text:20 text2:20"));
    // Another program is offered all of it and pastes from the one that has it, in a kind of their own.
    host.on_focus(host.ctx, 1, 0);
    host.on_focus(host.ctx, 2, 1);
    CHECK(hears(1, ALL_KINDS "selection primary:none keys:20 text:20 text2:20"));
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(1, conns[1].offer, 1, "sf", kinds[0], ends[1]);
    CHECK(hears(0, "no-keys:20 no-text:20 no-text2:20 send:application/x-own;format=7"));
    CHECK_EQ(pipes[(ends[0] - PIPES) / 2].writers, 1); // only the program's: its end is the end
    CHECK_EQ(test_write(NULL, file_sent, "own", 3), 3);
    test_close(NULL, file_sent);
    CHECK(drains(ends[0], "own"));
    // A selection in place of it, in the same program, in another, and none.
    source(1, SOURCE, own);
    source(1, SOURCE_2, own);
    ask(1, DATA_DEVICE, 1, "uu", SOURCE, 1);
    CHECK(hears(0, "cancelled"));
    ask(1, DATA_DEVICE, 1, "uu", SOURCE_2, 1);
    CHECK(hears(1, OWN_KINDS "selection cancelled " OWN_KINDS "selection"));
    ask(0, DATA_DEVICE, 1, "uu", SOURCE, 1);
    CHECK(hears(1, "cancelled2 " ALL_KINDS "selection"));
    CHECK(hears(0, "send:text/plain;charset=utf-8"));
    test_close(NULL, file_sent); // it writes nothing
    ask(0, DATA_DEVICE, 1, "uu", 0, 1);
    CHECK(hears(0, "cancelled"));
    CHECK(hears(1, "selection:none"));
    CHECK(is_told(""));
    // A program that ends: what the host has of its selection can still be pasted, and no more than that.
    source(2, SOURCE, kinds);
    source(2, PRIMARY_SOURCE, own);
    ask(2, PRIMARY_DEVICE, 0, "uu", PRIMARY_SOURCE, 1);
    CHECK(hears(1, "primary-offer kind:application/x-own;format=7 primary"));
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(1, conns[1].offer, 0, "sf", own[0], ends[1]);
    CHECK(hears(2, "primary-send:application/x-own;format=7"));
    CHECK_EQ(test_write(NULL, file_sent, "marked", 6), 6);
    test_close(NULL, file_sent);
    CHECK(drains(ends[0], "marked"));
    ask(2, DATA_DEVICE, 1, "uu", SOURCE, 1);
    CHECK(hears(2, "send:text/plain;charset=utf-8"));
    CHECK_EQ(test_write(NULL, file_sent, "last", 4), 4);
    test_close(NULL, file_sent);
    CHECK(is_told("copied 4;"));
    forget();
    conns[2].closed = 1;
    CHECK(hears(1, HOST_TEXT " primary:none"));
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(1, conns[1].offer, 1, "sf", "text/plain", ends[1]);
    CHECK(drains(ends[0], "last"));
    // The host's own in place of a program's, a picture of it, and a device made while it has the keyboard.
    source(0, SOURCE_2, own);
    ask(0, SOURCE_2, 0, "s", "image/png");
    ask(0, DATA_DEVICE, 1, "uu", SOURCE_2, 1);
    CHECK(hears(0, "send2:image/png"));
    CHECK_EQ(test_write(NULL, file_sent, "PNG", 3), 3);
    test_close(NULL, file_sent);
    CHECK(is_told("copied image/png 3;"));
    forget();
    clip_set("host", 4, 0);
    host.on_clipboard_changed(host.ctx);
    CHECK(hears(0, "cancelled2"));
    CHECK(hears(1, HOST_TEXT));
    ask(1, DATA_DEVICE, 2, "");
    ask(1, DATA_MGR, 1, "uu", DATA_DEVICE, SEAT);
    CHECK(hears(1, HOST_TEXT));
    stop();
}

static void test_pointer_lock(void) {
    enum { ONESHOT = 1, PERSISTENT = 2 };
    start(0);
    connect_client(0);
    forget();
    // Asked before there is a window; the host is told with the window.
    ask(0, CONSTRAINTS, 1, "uuuuu", LOCK, SURFACE, POINTER, 0, PERSISTENT);
    CHECK(is_told(""));
    map_window(0);
    CHECK(is_told("window 1;lock 1 1;"));
    host.on_pointer_motion(host.ctx, 1, 3, 4, 0);
    CHECK(hears(0, "pointer:20 motion"));
    host.on_pointer_locked(host.ctx, 1, 0); // not now: it still wants it
    CHECK(hears(0, ""));
    host.on_pointer_locked(host.ctx, 1, 1);
    host.on_pointer_locked(host.ctx, 1, 1);
    CHECK(hears(0, "locked"));
    host.on_pointer_relative(host.ctx, 1, 1.5, -1, 1);
    host.on_pointer_relative(host.ctx, 1, 2, -3, 2);
    CHECK(hears(0, "relative:896:-1024"));
    host.on_pointer_locked(host.ctx, 1, 0);
    CHECK(hears(0, "unlocked"));
    CHECK(is_told(""));
    host.on_pointer_locked(host.ctx, 1, 1);
    CHECK(hears(0, "locked"));
    // Another lock at once: the host may not have let go in between, and answers for it anew.
    ask(0, LOCK, 0, "");
    ask(0, CONSTRAINTS, 1, "uuuuu", LOCK, SURFACE, POINTER, 0, PERSISTENT);
    CHECK(is_told("lock 1 0;lock 1 1;"));
    CHECK(hears(0, ""));
    host.on_pointer_locked(host.ctx, 1, 1);
    CHECK(hears(0, "locked"));
    ask(0, LOCK, 0, "");
    CHECK(is_told("lock 1 0;"));
    host.on_pointer_locked(host.ctx, 1, 0);
    CHECK(hears(0, ""));
    // Once: when it is over the client has to ask again.
    ask(0, CONSTRAINTS, 1, "uuuuu", LOCK, SURFACE, POINTER, 0, ONESHOT);
    CHECK(is_told("lock 1 1;"));
    host.on_pointer_locked(host.ctx, 1, 1);
    host.on_pointer_locked(host.ctx, 1, 0);
    CHECK(hears(0, "locked unlocked"));
    CHECK(is_told("lock 1 0;"));
    host.on_pointer_locked(host.ctx, 1, 1);
    CHECK(hears(0, ""));
    ask(0, LOCK, 0, "");
    // A pointer kept in a region is nothing that the host is asked for.
    ask(0, CONSTRAINTS, 2, "uuuuu", LOCK, SURFACE, POINTER, 0, PERSISTENT);
    host.on_pointer_locked(host.ctx, 1, 1);
    CHECK(hears(0, ""));
    ask(0, LOCK, 0, "");
    CHECK(is_told(""));
    // The cursor: none, and the client's picture, for which the host shows its own; and one by name.
    ask(0, POINTER, 0, "uuuu", 1, 0, 0, 0);
    CHECK(is_told("cursor 1 0;"));
    ask(0, POINTER, 0, "uuuu", 1, CURSOR, 0, 0);
    ask(0, POINTER, 0, "uuuu", 1, CURSOR, 0, 0);
    CHECK(is_told("cursor 1 1;"));
    ask(0, SHAPE, 1, "uu", 1, 9);
    CHECK(is_told("cursor 1 9;"));
    stop();
}

// ---- Snapshots -----------------------------------------------------------------------------------

static int save_id(void *ctx, int64_t id, SnapshotWriter *out) {
    (void)ctx;
    snapshot_put_u64(out, (uint64_t)id);
    return 0;
}
static int restore_id(void *ctx, SnapshotReader *in, int64_t *out) {
    (void)ctx;
    *out = (int64_t)snapshot_get_u64(in);
    return 0;
}
static const WaylandSnapshotOps snapshot_ops = {
    .save_conn = save_id, .save_file = save_id, .restore_conn = restore_id, .restore_file = restore_id};

static SnapshotWriter writer;
static SnapshotBuffer saved;

static void begin_section(void) {
    saved = (SnapshotBuffer){0};
    snapshot_writer_init(&writer, snapshot_collect, &saved);
    snapshot_begin(&writer, SNAPSHOT_DEVICE, 0);
}

// What a new compositor makes of the section.
static int restore_section(void) {
    snapshot_end(&writer);
    CHECK_EQ(snapshot_writer_finish(&writer), 0);
    snapshot_writer_release(&writer);
    wayland_compositor_free(comp);
    comp = wayland_compositor_new(&hal, &io, NULL);
    wayland_compositor_callbacks(comp, &host);
    told[0] = 0;
    SnapshotReader reader, body;
    uint32_t type, flags;
    CHECK_EQ(snapshot_reader_init(&reader, saved.data, saved.size), 0);
    CHECK_EQ(snapshot_next(&reader, &type, &flags, &body), 1);
    const int error = wayland_compositor_snapshot_restore(comp, &body, &snapshot_ops);
    free(saved.data);
    return error;
}

// The compositor again, from a snapshot of itself.
static void again(void) {
    turn();
    begin_section();
    CHECK_EQ(wayland_compositor_snapshot_save(comp, &writer, &snapshot_ops), 0);
    CHECK_EQ(restore_section(), 0);
}

static void test_snapshot(void) {
    static const char *const own[] = {"application/x-own;format=7", NULL};
    start(2);
    source(1, SOURCE, own);
    source(1, PRIMARY_SOURCE, own);
    ask(1, DATA_DEVICE, 1, "uu", SOURCE, 1);
    ask(1, PRIMARY_DEVICE, 0, "uu", PRIMARY_SOURCE, 1);
    host.on_focus(host.ctx, 1, 1);
    host.on_pointer_motion(host.ctx, 1, 3, 4, 0);
    turn();
    ask(0, TEXT, 1, "");
    ask(0, TEXT, 5, "uu", 2, 8);
    ask(0, TEXT, 6, "uuuu", 5, 6, 7, 8);
    ask(0, TEXT, 7, "");
    ask(0, TEXT, 6, "uuuu", 1, 1, 1, 1); // and this after the next commit
    ask(0, POINTER, 0, "uuuu", 1, 0, 0, 0);
    ask(0, CONSTRAINTS, 1, "uuuuu", LOCK, SURFACE, POINTER, 0, 2);
    turn();
    host.on_pointer_locked(host.ctx, 1, 1);
    CHECK(hears(0, NO_SELECTIONS "keys:20 text:20 text2:20 pointer:20 motion " OWN_KINDS "selection "
                   "primary-offer kind:application/x-own;format=7 primary locked"));
    forget();
    again();
    CHECK(is_told("window 1;text 1 1 2 8;caret 1 5 6 7 8;lock 1 1;cursor 1 0;window 2;"));
    CHECK(hears(0, "unlocked"));
    ask(0, TEXT, 7, "");
    CHECK(is_told("caret 1 1 1 1 1;"));
    host.on_ime_commit(host.ctx, 1, "a");
    host.on_pointer_locked(host.ctx, 1, 1);
    CHECK(hears(0, "preedit:0:0 commit done:2 locked"));
    // What was copied in the guest is pasted in it still, with the offers of before too.
    int64_t ends[2];
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(0, conns[0].offer, 0, "sf", own[0], ends[1]);
    CHECK(hears(1, "primary-send:application/x-own;format=7"));
    CHECK_EQ(test_write(NULL, file_sent, "marked", 6), 6);
    test_close(NULL, file_sent);
    CHECK(drains(ends[0], "marked"));
    clip_set("host", 4, 0);
    host.on_clipboard_changed(host.ctx);
    CHECK(hears(1, "cancelled"));
    CHECK(hears(0, HOST_TEXT));
    // A confined pointer is no lock there either. What the host has copied is the new host's, which the program
    // that has the keyboard already is offered without more ado.
    ask(0, LOCK, 0, "");
    ask(0, CONSTRAINTS, 2, "uuuuu", LOCK, SURFACE, POINTER, 0, 1);
    forget();
    again();
    CHECK(is_told("window 1;text 1 1 2 8;caret 1 1 1 1 1;cursor 1 0;window 2;"));
    host.on_focus(host.ctx, 1, 1);
    CHECK(hears(0, HOST_TEXT));
    CHECK(hears(1, ""));
    CHECK_EQ(test_pipe(NULL, ends), 0);
    ask(0, conns[0].offer, 1, "sf", "text/plain", ends[1]);
    CHECK(drains(ends[0], "host"));
    stop();
}

// A section that says of one object twice what it is, or what it has: refused, and nothing is written past the
// data of the first.
static size_t object_begin(uint32_t id, const char *interface) {
    size_t object = snapshot_tlv_open(&writer, WL_CTAG_OBJECT), record = snapshot_tlv_open(&writer, WL_OTAG_META);
    snapshot_put_u32(&writer, id);
    snapshot_put_string(&writer, interface);
    snapshot_put_u32(&writer, 1);
    snapshot_put_u32(&writer, 0);
    snapshot_tlv_close(&writer, record);
    return object;
}

static void object_end(size_t object, uint16_t data, const uint32_t *words, size_t count) {
    static const unsigned char zeros[512];
    size_t record = snapshot_tlv_open(&writer, data);
    for (size_t i = 0; i < count; ++i) snapshot_put_u32(&writer, words[i]);
    snapshot_put_bytes(&writer, zeros, sizeof(zeros));
    snapshot_tlv_close(&writer, record);
    snapshot_tlv_end(&writer);
    snapshot_tlv_close(&writer, object);
}

static size_t client_begin(void) {
    conns[0].closed = 1;
    begin_section();
    size_t client = snapshot_tlv_open(&writer, WL_TAG_CLIENT), record = snapshot_tlv_open(&writer, WL_CTAG_CONN);
    snapshot_put_u64(&writer, 0);
    snapshot_tlv_close(&writer, record);
    return client;
}

static int client_end(size_t client) {
    snapshot_tlv_end(&writer);
    snapshot_tlv_close(&writer, client);
    snapshot_tlv_end(&writer);
    return restore_section();
}

// Numbers that say more than there is: a snapshot may come from anybody.
static void test_numbers_of_a_snapshot(void) {
    start(0);
    // A pool lives as long as its buffers, whoever goes first and whatever the snapshot says of it.
    for (int order = 0; order < 2; ++order) {
        size_t client = client_begin();
        for (int k = 0; k < 2; ++k) {
            if (k == order) object_end(object_begin(5, "wl_shm_pool"), WL_OTAG_SHM_POOL, NULL, 0);
            else object_end(object_begin(6, "wl_buffer"), WL_OTAG_BUFFER, (const uint32_t[]){5}, 1);
        }
        CHECK_EQ(client_end(client), 0);
    }
    // The last frame has no row longer than its bytes.
    const uint32_t frames[][4] = {{4, 2, 16, 1}, {1000, 2, 16, 1}, {0x40000000, 1, 4, 1}, {4, 0, 16, 1}};
    for (size_t i = 0; i < sizeof(frames) / sizeof(frames[0]); ++i) {
        size_t client = client_begin(), object = object_begin(5, "wl_surface");
        static const unsigned char zeros[512];
        size_t record = snapshot_tlv_open(&writer, WL_OTAG_SURFACE);
        snapshot_put_bytes(&writer, zeros, sizeof(zeros));
        snapshot_tlv_close(&writer, record);
        object_end(object, WL_OTAG_LAST_FRAME, frames[i], 4);
        CHECK_EQ(client_end(client), i ? -LINUX_EINVAL : 0);
    }
    stop();
}

static void test_damaged_snapshot(void) {
    static const struct { const char *first, *second; uint16_t data; } cases[] = {
        {"zwp_pointer_constraint_v1", "wl_surface", 0}, {"wl_surface", "wl_surface", 0},
        {"zwp_pointer_constraint_v1", NULL, WL_OTAG_CONSTRAINT}, {"wl_shm_pool", NULL, WL_OTAG_SHM_POOL},
        {"wl_buffer", NULL, WL_OTAG_BUFFER}, {"wl_surface", NULL, WL_OTAG_SURFACE},
        {"xdg_positioner", NULL, WL_OTAG_POSITIONER}, {"wl_data_source", NULL, WL_OTAG_DATA_SOURCE},
        {"zwp_linux_buffer_params_v1", NULL, WL_OTAG_DMABUF_PARAMS}, {"zwp_text_input_v3", NULL, WL_OTAG_TEXT_INPUT},
    };
    static const unsigned char zeros[512];
    start(0);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        for (int times = 1; times <= 2; ++times) { // once is a whole object: it is the second that is wrong
            if (cases[i].second && times == 1) continue;
            size_t client = client_begin(), record;
            size_t object = snapshot_tlv_open(&writer, WL_CTAG_OBJECT);
            for (int k = 0; k < (cases[i].second ? 2 : 1); ++k) {
                record = snapshot_tlv_open(&writer, WL_OTAG_META);
                snapshot_put_u32(&writer, 5);
                snapshot_put_string(&writer, k ? cases[i].second : cases[i].first);
                snapshot_put_u32(&writer, 1);
                snapshot_put_u32(&writer, 0);
                snapshot_tlv_close(&writer, record);
            }
            for (int k = 0; cases[i].data && k < times; ++k) {
                record = snapshot_tlv_open(&writer, cases[i].data);
                snapshot_put_bytes(&writer, zeros, sizeof(zeros));
                snapshot_tlv_close(&writer, record);
            }
            snapshot_tlv_end(&writer);
            snapshot_tlv_close(&writer, object);
            const int error = client_end(client);
            if ((error != 0) != (times == 2)) fprintf(stderr, "case %zu, %d times\n", i, times);
            CHECK_EQ(error, times == 2 ? -LINUX_EINVAL : 0);
        }
    }
    stop();
}

int main(void) {
    test_text_input();
    test_long_text();
    test_host_clipboard();
    test_selection();
    test_pointer_lock();
    test_snapshot();
    test_damaged_snapshot();
    test_numbers_of_a_snapshot();
    return check_result();
}
