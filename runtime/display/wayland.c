// The Wayland compositor's protocol (wayland.h): its clients' objects and requests, and what it
// asks of the display (HostDisplayHal) and of where it runs (WaylandIo). No host's headers: the
// same code serves a host's sockets (wayland_posix.c) and the instance's own (refactor/40-display.md).
#define _POSIX_C_SOURCE 200809L

#include "wayland.h"
#include "core/linux_errno.h"
#include "core/snapshot/device.h"
#include "core/snapshot/snapshot.h"

#include <math.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

// ============================================================================
// Minimal US-QWERTY XKB keymap sent via wl_keyboard.keymap
// ============================================================================
static const char kUsQwertyKeymap[] =
"xkb_keymap {\n"
"xkb_keycodes \"evdev+aliases(qwerty)\" {\n"
"  minimum = 8; maximum = 255;\n"
"  <ESC> = 9; <AE01> = 10; <AE02> = 11; <AE03> = 12; <AE04> = 13; <AE05> = 14;\n"
"  <AE06> = 15; <AE07> = 16; <AE08> = 17; <AE09> = 18; <AE10> = 19; <AE11> = 20;\n"
"  <AE12> = 21; <BKSP> = 22; <TAB> = 23;\n"
"  <AD01> = 24; <AD02> = 25; <AD03> = 26; <AD04> = 27; <AD05> = 28; <AD06> = 29;\n"
"  <AD07> = 30; <AD08> = 31; <AD09> = 32; <AD10> = 33; <AD11> = 34; <AD12> = 35;\n"
"  <RTRN> = 36; <LCTL> = 37;\n"
"  <AC01> = 38; <AC02> = 39; <AC03> = 40; <AC04> = 41; <AC05> = 42; <AC06> = 43;\n"
"  <AC07> = 44; <AC08> = 45; <AC09> = 46; <AC10> = 47; <AC11> = 48; <TLDE> = 49;\n"
"  <LFSH> = 50; <BKSL> = 51;\n"
"  <AB01> = 52; <AB02> = 53; <AB03> = 54; <AB04> = 55; <AB05> = 56; <AB06> = 57;\n"
"  <AB07> = 58; <AB08> = 59; <AB09> = 60; <AB10> = 61; <RTSH> = 62;\n"
"  <LALT> = 64; <SPCE> = 65; <CAPS> = 66;\n"
"  <FK01> = 67; <FK02> = 68; <FK03> = 69; <FK04> = 70; <FK05> = 71; <FK06> = 72;\n"
"  <FK07> = 73; <FK08> = 74; <FK09> = 75; <FK10> = 76; <FK11> = 95; <FK12> = 96;\n"
"  <RCTL> = 105; <RALT> = 108;\n"
"  <HOME> = 110; <UP> = 111; <PGUP> = 112; <LEFT> = 113; <RGHT> = 114;\n"
"  <END> = 115; <DOWN> = 116; <PGDN> = 117; <INS> = 118; <DELE> = 119;\n"
"  <LWIN> = 133; <RWIN> = 134;\n"
"};\n"
"xkb_types \"complete\" {\n"
"  virtual_modifiers NumLock,Alt,LevelThree,LAlt,RAlt,RControl,LControl,ScrollLock,LevelFive,AltGr,Meta,Super,Hyper;\n"
"  type \"ONE_LEVEL\" { modifiers= none; level_name[Level1]= \"Any\"; };\n"
"  type \"TWO_LEVEL\" { modifiers= Shift; map[Shift]= Level2; level_name[Level1]= \"Base\"; level_name[Level2]= \"Shift\"; };\n"
"  type \"ALPHABETIC\" { modifiers= Shift+Lock; map[Shift]= Level2; map[Lock]= Level2; level_name[Level1]= \"Base\"; level_name[Level2]= \"Caps\"; };\n"
"};\n"
"xkb_compatibility \"complete\" {\n"
"  interpret Shift_L+AnyOf(all) { action= SetMods(modifiers=Shift); };\n"
"  interpret Shift_R+AnyOf(all) { action= SetMods(modifiers=Shift); };\n"
"  interpret Control_L+AnyOf(all) { action= SetMods(modifiers=Control); };\n"
"  interpret Control_R+AnyOf(all) { action= SetMods(modifiers=Control); };\n"
"  interpret Alt_L+AnyOf(all) { action= SetMods(modifiers=Mod1); };\n"
"  interpret Alt_R+AnyOf(all) { action= SetMods(modifiers=Mod1); };\n"
"  interpret Super_L+AnyOf(all) { action= SetMods(modifiers=Mod4); };\n"
"  interpret Super_R+AnyOf(all) { action= SetMods(modifiers=Mod4); };\n"
"  interpret Caps_Lock+AnyOfOrNone(all) { action= LockMods(modifiers=Lock); };\n"
"};\n"
"xkb_symbols \"pc+us\" {\n"
"  name[Group1] = \"English (US)\";\n"
"  key <ESC> { [ Escape ] };\n"
"  key <AE01> { [ 1, exclam ] }; key <AE02> { [ 2, at ] }; key <AE03> { [ 3, numbersign ] };\n"
"  key <AE04> { [ 4, dollar ] }; key <AE05> { [ 5, percent ] }; key <AE06> { [ 6, asciicircum ] };\n"
"  key <AE07> { [ 7, ampersand ] }; key <AE08> { [ 8, asterisk ] }; key <AE09> { [ 9, parenleft ] };\n"
"  key <AE10> { [ 0, parenright ] }; key <AE11> { [ minus, underscore ] }; key <AE12> { [ equal, plus ] };\n"
"  key <BKSP> { [ BackSpace ] }; key <TAB> { [ Tab, ISO_Left_Tab ] };\n"
"  key <AD01> { [ q, Q ] }; key <AD02> { [ w, W ] }; key <AD03> { [ e, E ] }; key <AD04> { [ r, R ] };\n"
"  key <AD05> { [ t, T ] }; key <AD06> { [ y, Y ] }; key <AD07> { [ u, U ] }; key <AD08> { [ i, I ] };\n"
"  key <AD09> { [ o, O ] }; key <AD10> { [ p, P ] }; key <AD11> { [ bracketleft, braceleft ] };\n"
"  key <AD12> { [ bracketright, braceright ] }; key <RTRN> { [ Return ] }; key <LCTL> { [ Control_L ] };\n"
"  key <AC01> { [ a, A ] }; key <AC02> { [ s, S ] }; key <AC03> { [ d, D ] }; key <AC04> { [ f, F ] };\n"
"  key <AC05> { [ g, G ] }; key <AC06> { [ h, H ] }; key <AC07> { [ j, J ] }; key <AC08> { [ k, K ] };\n"
"  key <AC09> { [ l, L ] }; key <AC10> { [ semicolon, colon ] }; key <AC11> { [ apostrophe, quotedbl ] };\n"
"  key <TLDE> { [ grave, asciitilde ] }; key <LFSH> { [ Shift_L ] }; key <BKSL> { [ backslash, bar ] };\n"
"  key <AB01> { [ z, Z ] }; key <AB02> { [ x, X ] }; key <AB03> { [ c, C ] }; key <AB04> { [ v, V ] };\n"
"  key <AB05> { [ b, B ] }; key <AB06> { [ n, N ] }; key <AB07> { [ m, M ] }; key <AB08> { [ comma, less ] };\n"
"  key <AB09> { [ period, greater ] }; key <AB10> { [ slash, question ] }; key <RTSH> { [ Shift_R ] };\n"
"  key <LALT> { [ Alt_L ] }; key <SPCE> { [ space ] }; key <CAPS> { [ Caps_Lock ] };\n"
"  key <FK01> { [ F1 ] }; key <FK02> { [ F2 ] }; key <FK03> { [ F3 ] }; key <FK04> { [ F4 ] };\n"
"  key <FK05> { [ F5 ] }; key <FK06> { [ F6 ] }; key <FK07> { [ F7 ] }; key <FK08> { [ F8 ] };\n"
"  key <FK09> { [ F9 ] }; key <FK10> { [ F10 ] }; key <FK11> { [ F11 ] }; key <FK12> { [ F12 ] };\n"
"  key <RCTL> { [ Control_R ] }; key <RALT> { [ Alt_R ] };\n"
"  key <HOME> { [ Home ] }; key <UP> { [ Up ] }; key <PGUP> { [ Prior ] }; key <LEFT> { [ Left ] };\n"
"  key <RGHT> { [ Right ] }; key <END> { [ End ] }; key <DOWN> { [ Down ] }; key <PGDN> { [ Next ] };\n"
"  key <INS> { [ Insert ] }; key <DELE> { [ Delete ] };\n"
"  key <LWIN> { [ Super_L ] }; key <RWIN> { [ Super_R ] };\n"
"  modifier_map Shift { <LFSH>, <RTSH> };\n"
"  modifier_map Lock { <CAPS> };\n"
"  modifier_map Control { <LCTL>, <RCTL> };\n"
"  modifier_map Mod1 { <LALT>, <RALT> };\n"
"  modifier_map Mod4 { <LWIN>, <RWIN> };\n"
"};\n"
"};\n";

// ============================================================================
// Constants & Object Types
// ============================================================================

enum {
    WL_MAX_CLIENTS = 32,
    WL_MAX_OBJECTS = 2048,
    WL_BUF_CAP     = 131072,
    WL_FD_QUEUE    = 64,
    WL_SOURCE_MIMES = 64,
    WL_TEXT_MAX    = 4000, // bytes of a string in zwp_text_input_v3
};

enum {
    GLOBAL_COMPOSITOR    = 1,
    GLOBAL_SHM           = 2,
    GLOBAL_XDG_WM_BASE   = 3,
    GLOBAL_SEAT          = 4,
    GLOBAL_OUTPUT        = 5,
    GLOBAL_SUBCOMP       = 6,
    GLOBAL_DATA_MGR      = 7,
    GLOBAL_DECORATION    = 8,
    GLOBAL_VIEWPORTER    = 9,
    GLOBAL_TEXT_INPUT_V3 = 10,
    GLOBAL_POINTER_CONSTRAINTS = 11,
    GLOBAL_RELATIVE_POINTER = 12,
    GLOBAL_DMABUF = 13,
    GLOBAL_FRACTIONAL_SCALE = 14,
    GLOBAL_CURSOR_SHAPE = 15,
    GLOBAL_POINTER_GESTURES = 16,
    GLOBAL_LAYER_SHELL = 17,
    GLOBAL_PRIMARY_SELECTION = 18,
    GLOBAL_XDG_ACTIVATION = 19,
    GLOBAL_TOPLEVEL_ICON = 20,
    GLOBAL_IDLE_INHIBIT = 21,
    GLOBAL_DRM = 22,
};

#ifdef OBJ_REGION
#undef OBJ_REGION
#endif
typedef enum {
    OBJ_NONE = 0,
    OBJ_DISPLAY,
    OBJ_REGISTRY,
    OBJ_CALLBACK,
    OBJ_COMPOSITOR,
    OBJ_SURFACE,
    OBJ_REGION,
    OBJ_SHM,
    OBJ_SHM_POOL,
    OBJ_BUFFER,
    OBJ_XDG_WM_BASE,
    OBJ_XDG_POSITIONER,
    OBJ_XDG_SURFACE,
    OBJ_XDG_TOPLEVEL,
    OBJ_XDG_POPUP,
    OBJ_SEAT,
    OBJ_POINTER,
    OBJ_KEYBOARD,
    OBJ_TOUCH,
    OBJ_OUTPUT,
    OBJ_SUBCOMPOSITOR,
    OBJ_SUBSURFACE,
    OBJ_DATA_MGR,
    OBJ_DATA_DEVICE,
    OBJ_DATA_SOURCE,
    OBJ_DATA_OFFER,
    OBJ_DECORATION_MGR,
    OBJ_DECORATION,
    OBJ_VIEWPORTER,
    OBJ_VIEWPORT,
    OBJ_FRACTIONAL_SCALE_MGR,
    OBJ_FRACTIONAL_SCALE,
    OBJ_TEXT_INPUT_MGR_V3,
    OBJ_TEXT_INPUT_V3,
    OBJ_POINTER_CONSTRAINTS,
    OBJ_POINTER_CONSTRAINT,
    OBJ_RELATIVE_POINTER_MGR,
    OBJ_RELATIVE_POINTER,
    OBJ_DMABUF,
    OBJ_DMABUF_PARAMS,
    OBJ_CURSOR_SHAPE_MGR,
    OBJ_CURSOR_SHAPE_DEV,
    OBJ_POINTER_GESTURES,
    OBJ_PINCH_GESTURE,
    OBJ_SWIPE_GESTURE,
    OBJ_LAYER_SHELL,
    OBJ_LAYER_SURFACE,
    OBJ_PRIMARY_SELECTION_MGR,
    OBJ_PRIMARY_SELECTION_DEVICE,
    OBJ_PRIMARY_SELECTION_SOURCE,
    OBJ_PRIMARY_SELECTION_OFFER,
    OBJ_XDG_ACTIVATION,
    OBJ_XDG_ACTIVATION_TOKEN,
    OBJ_TOPLEVEL_ICON_MGR,
    OBJ_TOPLEVEL_ICON,
    OBJ_IDLE_INHIBIT_MGR,
    OBJ_IDLE_INHIBITOR,
    OBJ_DMABUF_FEEDBACK,
    OBJ_WL_DRM,
} WlObjKind;

typedef struct WlClient WlClient;

typedef struct {
    int64_t file;       // WaylandIo's
    const void *mapped; // its view, NULL for none
    size_t size;
    int refcount; // its wl_shm_pool, and each buffer of it
} WlShmPool;

typedef struct {
    WlShmPool *pool;
    uint32_t gpu_resource; // non-zero for zwp_linux_dmabuf_v1 zero-copy GPU textures
    int32_t offset;
    int32_t width;
    int32_t height;
    int32_t stride;
    uint32_t format; // wl_shm: 0=ARGB8888, 1=XRGB8888; dmabuf: DRM fourcc
    uint32_t obj_id;
} WlBuffer;

typedef struct {
    uint32_t gpu_resource;
    int32_t stride;
    int32_t offset;
} WlDmabufParams;

typedef struct {
    int32_t x, y, width, height;
} WlRect;

typedef struct {
    WlRect size;
    WlRect anchor_rect;
    uint32_t anchor, gravity;
} WlPositioner;

typedef struct {
    uint32_t obj_id;
    uint32_t win_id;      // non-zero once host window is created
    int has_window;
    int is_xdg;
    int is_popup;
    int is_csd;
    int maximized;
    int fullscreen; // xdg_toplevel.set_fullscreen: configured to the screen's size
    int activated;
    int minimized;
    int minimize_on_map;
    int resizing;
    int is_subsurface;
    int sub_desync;
    int is_cursor;
    int xdg_configured;
    uint32_t parent_surface_id;
    int32_t sub_x;
    int32_t sub_y;
    int32_t sub_pending_x;
    int32_t sub_pending_y;
    uint32_t xdg_surface_id;
    uint32_t xdg_toplevel_id;
    uint32_t toplevel_parent_id;
    uint32_t layer_surface_id;
    uint32_t layer_w, layer_h;
    int layer_configured;
    uint32_t resize_serial;
    uint32_t pending_ack;
    uint32_t xdg_popup_id;
    uint32_t popup_parent_id;
    WlRect popup_rect;
    uint32_t pending_buffer_id;
    int has_pending_buffer;
    int has_buf_damage;
    int32_t buf_dmg_x1, buf_dmg_y1, buf_dmg_x2, buf_dmg_y2;
    int has_surf_damage;
    int32_t surf_dmg_x1, surf_dmg_y1, surf_dmg_x2, surf_dmg_y2;
    uint32_t pending_frame_cb;
    uint32_t last_frame_ms;
    int32_t buffer_scale;
    WlRect vp_source; // wl_fixed coordinates before applying buffer_scale
    int32_t vp_dst_w;
    int32_t vp_dst_h;
    int32_t width;
    int32_t height;
    int32_t frame_width;
    int32_t frame_height;
    WlRect geometry, pending_geometry;
    HostWindowSizeLimits size_limits, pending_size_limits;
    HostWindowPolicy host_policy;
    int title_set;
    int wine_app;
    char title[256];
    char app_id[256];
    uint8_t *last_pixels;
    uint32_t last_gpu_res;
    int32_t last_w;
    int32_t last_h;
    int32_t last_stride;
    int32_t last_scale;
    int last_alpha;
    uint32_t cursor_shape; // while the pointer is on it: what win_set_cursor_shape takes
} WlSurface;

// A client's wl_data_source, or its like for the primary selection: the kinds it can write.
typedef struct {
    uint32_t obj_id;
    char *mimes[WL_SOURCE_MIMES];
    size_t mime_count;
} WlDataSource;

// The clipboard, or the primary selection (what is marked). Its owner's source writes it into the pipe of
// whoever pastes. The host's clipboard is a copy of the text or picture in it (HostDisplayHal).
typedef struct {
    WlClient *owner; // NULL: the host's, or nobody's
    uint32_t source; // the owner's
    int host;        // the host's clipboard has it
    uint32_t serial; // of when it was set: an offer of an earlier one (WlObject.aux_id) gives nothing
} WlSelection;

enum { SELECTION_CLIPBOARD, SELECTION_PRIMARY, SELECTIONS };

typedef struct {
    int64_t file; // the read end of the pipe a client writes its selection to, -1 for none
    int png;      // what it writes, or text
    char *buf;
    size_t len;
    size_t cap;
} WlClipRead;

// What a client is pasting from the host: as much at a time as its pipe takes.
typedef struct WlPaste {
    struct WlPaste *next;
    int64_t file;
    char *bytes;
    size_t size, done;
} WlPaste;

// What a client says of a text field of its.
typedef struct {
    int enabled;
    int has_caret; // it said where the caret is, which may be the empty rectangle
    WlRect caret;
    uint32_t hint, purpose;
} WlTextState;

// It is entered while its client has the keyboard. What is said of the field counts from the commit on.
typedef struct {
    uint32_t obj_id;
    uint32_t commit_serial;
    WlTextState now, pending;
} WlTextInput;

// A zwp_locked_pointer_v1 or zwp_confined_pointer_v1 on the surface aux_id, 0 once it is over.
typedef struct {
    int confine; // which the host is not asked for: it never takes effect
    int oneshot;
    int active;  // the client was told that it has the pointer
} WlConstraint;

typedef struct {
    uint32_t id;
    WlObjKind kind;
    uint32_t version;
    void *data;
    uint32_t aux_id; // e.g., surface_id for xdg_surface/xdg_toplevel/xdg_popup
} WlObject;

struct WlClient {
    WaylandCompositor *comp;
    int64_t conn; // WaylandIo's
    int dead;
    uint8_t in_buf[WL_BUF_CAP];
    size_t in_len;
    int64_t in_fds[WL_FD_QUEUE];
    size_t in_fd_head;
    size_t in_fd_count;
    uint8_t out_buf[WL_BUF_CAP];
    size_t out_len;
    WlObject objects[WL_MAX_OBJECTS];
    size_t object_count;
    uint32_t pointer_ids[8];
    size_t pointer_count;
    uint32_t keyboard_ids[8];
    size_t keyboard_count;
    uint32_t text_input_ids[8];
    size_t text_input_count;
    uint32_t data_device_ids[8];
    size_t data_device_count;
    uint32_t primary_device_ids[8];
    size_t primary_device_count;
    uint32_t next_server_id;
    uint32_t output_ids[4];
    size_t output_count;
    uint32_t pointer_focus_surface;
    double pointer_x, pointer_y;
    uint32_t resize_press_window, resize_press_serial;
    struct {
        uint32_t surface_id, win_id, time_ms;
        double x, y;
    } popup_press;
    uint32_t keyboard_focus_surface;
};

typedef enum {
    EV_POINTER_MOTION,
    EV_POINTER_RELATIVE,
    EV_POINTER_LOCKED,
    EV_POINTER_BUTTON,
    EV_POINTER_AXIS,
    EV_SCROLL_PRECISE,
    EV_GESTURE,
    EV_POINTER_LEAVE,
    EV_KEY,
    EV_IME_PREEDIT,
    EV_IME_COMMIT,
    EV_FOCUS,
    EV_MINIMIZED,
    EV_CONFIGURE,
    EV_CLOSE,
    EV_CLIPBOARD_CHANGED,
    EV_DROP_FILES,
    EV_SCALE_CHANGED,
} HostEvKind;

typedef struct {
    HostEvKind kind;
    uint32_t win_id;
    double x, y;
    uint32_t u1, u2, u3, u4, time_ms;
    int32_t w, h;
    char *text; // the event's own
} HostEvent;

struct WaylandCompositor {
    WaylandIo io;
    int legacy_wine_popups;
    HostDisplayHal hal;
    WlClient *clients[WL_MAX_CLIENTS];
    uint32_t next_win_id;
    uint32_t next_serial;
    uint32_t next_server_id;
    int64_t keymap_fd; // WaylandIo's file of kUsQwertyKeymap, -1 for none
    // The keys held down (evdev codes, a bit each). A host's keyboard repeats a held key's press (a
    // browser's keydown, macOS's keyDown); a client repeats it itself (repeat_info) and is told once.
    uint32_t keys_down[256 / 32];
    uint32_t keymap_size;
    int64_t dmabuf_table_fd; // WaylandIo's file of zwp_linux_dmabuf_feedback_v1 format_table
    uint32_t dmabuf_table_size;
    WlSelection selections[SELECTIONS];
    WlClipRead clip_read; // for the host's clipboard
    WlPaste *pastes;
    uint32_t idle_inhibitors;

    HostEvent *ev_queue; // what the host told and the next dispatch takes, oldest first
    size_t ev_count, ev_capacity;
};

// ============================================================================
// Helpers: time, alignment, keymap memfd
// ============================================================================

// DRM's names of pixel formats (drm_fourcc.h).
#define DRM_FOURCC(a, b, c, d) ((uint32_t)(a) | (uint32_t)(b) << 8 | (uint32_t)(c) << 16 | (uint32_t)(d) << 24)
#define DRM_ARGB8888 DRM_FOURCC('A', 'R', '2', '4')
#define DRM_XRGB8888 DRM_FOURCC('X', 'R', '2', '4')
#define DRM_ABGR8888 DRM_FOURCC('A', 'B', '2', '4')
#define DRM_XBGR8888 DRM_FOURCC('X', 'B', '2', '4')

// The formats and modifiers a client's dmabuf may have, laid out as the file of
// zwp_linux_dmabuf_feedback_v1.format_table is. Modifier 0 is DRM_FORMAT_MOD_LINEAR.
static const struct { uint32_t format, pad; uint64_t modifier; } dmabuf_formats[] = {
    {DRM_ARGB8888, 0, 0},
    {DRM_XRGB8888, 0, 0},
    {DRM_ABGR8888, 0, 0},
    {DRM_XBGR8888, 0, 0},
};
#define DMABUF_FORMATS (sizeof(dmabuf_formats) / sizeof(dmabuf_formats[0]))

static int drm_format_has_alpha(uint32_t format) {
    return format == DRM_ARGB8888 || format == DRM_ABGR8888;
}

static uint32_t now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

static size_t align4(size_t n) {
    return (n + 3u) & ~(size_t)3u;
}

static int32_t wl_fixed(double v) {
    return (int32_t)llround(v * 256.0);
}

static int64_t create_keymap_fd(const WaylandIo *io, uint32_t *out_size) {
    size_t len = sizeof(kUsQwertyKeymap); // includes trailing NUL as required by XKB_V1
    int64_t file = io->memory_file(io->ctx, kUsQwertyKeymap, len);
    if (file < 0) return -1;
    *out_size = (uint32_t)len;
    return file;
}

// ============================================================================
// Wire Output Builder & Flush
// ============================================================================

typedef struct {
    uint8_t data[4096];
    size_t len;
} WlMsg;

static void msg_begin(WlMsg *m, uint32_t obj_id, uint16_t opcode) {
    m->len = 8;
    memcpy(m->data, &obj_id, 4);
    uint32_t word1 = opcode;
    memcpy(m->data + 4, &word1, 4);
}

static void msg_u32(WlMsg *m, uint32_t v) {
    if (m->len + 4 > sizeof(m->data)) return;
    memcpy(m->data + m->len, &v, 4);
    m->len += 4;
}

static void msg_i32(WlMsg *m, int32_t v) {
    msg_u32(m, (uint32_t)v);
}

static void msg_str(WlMsg *m, const char *s) {
    if (!s) { msg_u32(m, 0); return; }
    size_t slen = strlen(s) + 1;
    size_t padded = align4(slen);
    if (m->len + 4 + padded > sizeof(m->data)) return;
    msg_u32(m, (uint32_t)slen);
    memset(m->data + m->len, 0, padded);
    memcpy(m->data + m->len, s, slen);
    m->len += padded;
}

static void msg_array(WlMsg *m, const void *buf, size_t byte_len) {
    size_t padded = align4(byte_len);
    if (m->len + 4 + padded > sizeof(m->data)) return;
    msg_u32(m, (uint32_t)byte_len);
    if (padded) {
        memset(m->data + m->len, 0, padded);
        if (byte_len) memcpy(m->data + m->len, buf, byte_len);
        m->len += padded;
    }
}

static void msg_finish(WlMsg *m) {
    uint32_t word1;
    memcpy(&word1, m->data + 4, 4);
    word1 = (word1 & 0xffffu) | ((uint32_t)m->len << 16);
    memcpy(m->data + 4, &word1, 4);
}

static void client_flush(WlClient *c) {
    const WaylandIo *io = &c->comp->io;
    while (c->out_len > 0 && !c->dead) {
        int64_t n = io->send(io->ctx, c->conn, c->out_buf, c->out_len, NULL, 0);
        if (n > 0) {
            if ((size_t)n < c->out_len)
                memmove(c->out_buf, c->out_buf + n, c->out_len - (size_t)n);
            c->out_len -= (size_t)n;
        } else if (n == WAYLAND_IO_AGAIN) {
            break;
        } else {
            c->dead = 1;
            break;
        }
    }
}

static void client_send(WlClient *c, WlMsg *m) {
    msg_finish(m);
    if (c->dead) return;
    if (c->out_len + m->len > sizeof(c->out_buf)) {
        client_flush(c);
        if (c->out_len + m->len > sizeof(c->out_buf)) { c->dead = 1; return; }
    }
    memcpy(c->out_buf + c->out_len, m->data, m->len);
    c->out_len += m->len;
}

static void client_send_with_fd(WlClient *c, WlMsg *m, int64_t send_fd) {
    msg_finish(m);
    if (c->dead) return;
    client_flush(c);
    const WaylandIo *io = &c->comp->io;
    int64_t n = c->out_len ? -1 : io->send(io->ctx, c->conn, m->data, m->len, &send_fd, 1);
    if (n != (int64_t)m->len) c->dead = 1;
}

// ============================================================================
// Object Table Management
// ============================================================================

static WlObject *obj_find(WlClient *c, uint32_t id) {
    for (size_t i = 0; i < c->object_count; ++i)
        if (c->objects[i].id == id) return &c->objects[i];
    return NULL;
}

static WlSurface *surface_find(WlClient *c, uint32_t id) {
    WlObject *object = obj_find(c, id);
    return object && object->kind == OBJ_SURFACE ? object->data : NULL;
}

static void surface_hide_window(WlClient *c, WlSurface *s) {
    if (!s->has_window) return;
    s->has_window = 0;
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *object = &c->objects[i];
        WlSurface *child = object->kind == OBJ_SURFACE ? object->data : NULL;
        if (child && child->parent_surface_id == s->obj_id) surface_hide_window(c, child);
    }
    if (c->comp->hal.win_destroy) c->comp->hal.win_destroy(c->comp->hal.ctx, s->win_id);
}

static WlObject *obj_add(WlClient *c, uint32_t id, WlObjKind kind, uint32_t version, void *data) {
    if (!id) return NULL;
    WlObject *existing = obj_find(c, id);
    if (existing) {
        existing->kind = kind;
        existing->version = version;
        existing->data = data;
        existing->aux_id = 0;
        return existing;
    }
    if (c->object_count >= WL_MAX_OBJECTS) return NULL;
    WlObject *o = &c->objects[c->object_count++];
    *o = (WlObject){.id = id, .kind = kind, .version = version, .data = data};
    return o;
}

static void shm_pool_unref(WaylandCompositor *comp, WlShmPool *p) {
    if (!p) return;
    if (--p->refcount > 0) return;
    if (p->mapped) comp->io.unmap(comp->io.ctx, p->mapped, p->size);
    if (p->file >= 0) comp->io.close(comp->io.ctx, p->file);
    free(p);
}

static void source_free(WlDataSource *source) {
    if (!source) return;
    for (size_t i = 0; i < source->mime_count; ++i) free(source->mimes[i]);
    free(source);
}

static WlTextInput *text_input_at(WlClient *c, size_t index) {
    WlObject *object = index < c->text_input_count ? obj_find(c, c->text_input_ids[index]) : NULL;
    return object && object->kind == OBJ_TEXT_INPUT_V3 ? object->data : NULL;
}

// The keyboard is gone from the client, and what its text inputs said with it.
static void forget_text(WlClient *c) {
    for (size_t i = 0; i < c->text_input_count; ++i) {
        WlTextInput *ti = text_input_at(c, i);
        if (ti) ti->now = ti->pending = (WlTextState){0};
    }
}

static void source_gone(WlClient *c, uint32_t source);

static void obj_destroy_data(WlClient *c, WlObject *o) {
    if (!o) return;
    if (o->kind == OBJ_SHM_POOL) {
        shm_pool_unref(c->comp, o->data);
    } else if (o->kind == OBJ_BUFFER) {
        WlBuffer *b = o->data;
        if (b) { shm_pool_unref(c->comp, b->pool); free(b); }
    } else if (o->kind == OBJ_DMABUF_PARAMS) {
        free(o->data);
    } else if (o->kind == OBJ_SURFACE) {
        WlSurface *s = o->data;
        if (s) {
            o->data = NULL;
            surface_hide_window(c, s);
            if (c->pointer_focus_surface == s->obj_id) c->pointer_focus_surface = 0;
            if (c->keyboard_focus_surface == s->obj_id) {
                c->keyboard_focus_surface = 0;
                forget_text(c);
            }
            for (size_t i = 0; i < c->object_count; ++i) {
                WlObject *constraint = &c->objects[i];
                if (constraint->kind == OBJ_POINTER_CONSTRAINT && constraint->aux_id == o->id)
                    constraint->aux_id = 0;
            }
            free(s->last_pixels);
            free(s);
        }
    } else if (o->kind == OBJ_POINTER) {
        for (size_t i = 0; i < c->object_count; ++i) {
            WlObject *relative = &c->objects[i];
            if (relative->kind == OBJ_RELATIVE_POINTER && relative->aux_id == o->id)
                relative->aux_id = 0;
        }
        for (size_t i = 0; i < c->pointer_count; ++i)
            if (c->pointer_ids[i] == o->id) {
                c->pointer_ids[i] = c->pointer_ids[--c->pointer_count];
                break;
            }
    } else if (o->kind == OBJ_KEYBOARD) {
        for (size_t i = 0; i < c->keyboard_count; ++i)
            if (c->keyboard_ids[i] == o->id) {
                c->keyboard_ids[i] = c->keyboard_ids[--c->keyboard_count];
                break;
            }
    } else if (o->kind == OBJ_TEXT_INPUT_V3) {
        for (size_t i = 0; i < c->text_input_count; ++i)
            if (c->text_input_ids[i] == o->id) {
                c->text_input_ids[i] = c->text_input_ids[--c->text_input_count];
                break;
            }
        free(o->data);
    } else if (o->kind == OBJ_DATA_DEVICE) {
        for (size_t i = 0; i < c->data_device_count; ++i)
            if (c->data_device_ids[i] == o->id) {
                c->data_device_ids[i] = c->data_device_ids[--c->data_device_count];
                break;
            }
    } else if (o->kind == OBJ_PRIMARY_SELECTION_DEVICE) {
        for (size_t i = 0; i < c->primary_device_count; ++i)
            if (c->primary_device_ids[i] == o->id) {
                c->primary_device_ids[i] = c->primary_device_ids[--c->primary_device_count];
                break;
            }
    } else if (o->kind == OBJ_IDLE_INHIBITOR) {
        if (c->comp->idle_inhibitors > 0) {
            c->comp->idle_inhibitors--;
            if (c->comp->idle_inhibitors == 0 && c->comp->hal.set_idle_inhibit)
                c->comp->hal.set_idle_inhibit(c->comp->hal.ctx, 0);
        }
    } else if (o->kind == OBJ_DATA_SOURCE || o->kind == OBJ_PRIMARY_SELECTION_SOURCE) {
        source_gone(c, o->id);
        source_free(o->data);
    } else if (o->kind == OBJ_XDG_POSITIONER || o->kind == OBJ_POINTER_CONSTRAINT || o->kind == OBJ_DATA_OFFER) {
        free(o->data);
    }
    o->data = NULL;
}

static void send_delete_id(WlClient *c, uint32_t id) {
    WlMsg m;
    msg_begin(&m, 1, 1); // wl_display.delete_id
    msg_u32(&m, id);
    client_send(c, &m);
}

static void obj_remove(WlClient *c, uint32_t id, int notify_client) {
    for (size_t i = 0; i < c->object_count; ++i) {
        if (c->objects[i].id == id) {
            obj_destroy_data(c, &c->objects[i]);
            c->objects[i] = c->objects[--c->object_count];
            if (notify_client && id < 0xff000000u) send_delete_id(c, id);
            return;
        }
    }
}

static int64_t client_pop_fd(WlClient *c) {
    if (c->in_fd_count == 0) return -1;
    int64_t fd = c->in_fds[c->in_fd_head];
    c->in_fd_head = (c->in_fd_head + 1) % WL_FD_QUEUE;
    c->in_fd_count--;
    return fd;
}

// ============================================================================
// Wire Input Reader
// ============================================================================

typedef struct {
    const uint8_t *p;
    const uint8_t *end;
} WlReader;

static int rd_u32(WlReader *r, uint32_t *out) {
    if ((size_t)(r->end - r->p) < 4) return -1;
    memcpy(out, r->p, 4);
    r->p += 4;
    return 0;
}

static int rd_i32(WlReader *r, int32_t *out) {
    uint32_t v;
    if (rd_u32(r, &v)) return -1;
    *out = (int32_t)v;
    return 0;
}

static int rd_str(WlReader *r, char *dst, size_t cap) {
    uint32_t len;
    if (rd_u32(r, &len)) return -1;
    if (len == 0) {
        if (cap) dst[0] = '\0';
        return 0;
    }
    size_t padded = align4(len);
    if ((size_t)(r->end - r->p) < padded) return -1;
    if (cap) {
        size_t copy = len - 1;
        if (copy >= cap) copy = cap - 1;
        memcpy(dst, r->p, copy);
        dst[copy] = '\0';
    }
    r->p += padded;
    return 0;
}

// ============================================================================
// Protocol Events Helpers
// ============================================================================

static void send_callback_done(WlClient *c, uint32_t cb_id, uint32_t data) {
    WlMsg m;
    msg_begin(&m, cb_id, 0); // wl_callback.done
    msg_u32(&m, data);
    client_send(c, &m);
    obj_remove(c, cb_id, 1);
}

static void screen_size(const WaylandCompositor *comp, int32_t *width, int32_t *height) {
    *width = 1920, *height = 1080;
    if (comp->hal.get_screen_size) comp->hal.get_screen_size(comp->hal.ctx, width, height);
}

static uint32_t send_xdg_configure(WlClient *c, WlSurface *s, int32_t width, int32_t height,
                                   int activated, int maximized, int resizing) {
    if (s->xdg_toplevel_id) {
        WlObject *to = obj_find(c, s->xdg_toplevel_id);
        uint32_t tver = to ? to->version : 1;
        // xdg_toplevel v5: advertise supported WM capabilities once before initial configure.
        if (tver >= 5 && !s->xdg_configured) {
            WlMsg cap;
            msg_begin(&cap, s->xdg_toplevel_id, 3); // xdg_toplevel.wm_capabilities
            static const uint32_t kCaps[] = {1, 2, 3, 4}; // window_menu, maximize, fullscreen, minimize
            msg_array(&cap, kCaps, sizeof(kCaps));
            client_send(c, &cap);
        }
        // xdg_toplevel v4+: advertise current host viewport bounds so dialogs/windows fit cleanly.
        if (tver >= 4) {
            int32_t bw = 0, bh = 0;
            screen_size(c->comp, &bw, &bh);
            WlMsg bnd;
            msg_begin(&bnd, s->xdg_toplevel_id, 2); // xdg_toplevel.configure_bounds
            msg_i32(&bnd, bw);
            msg_i32(&bnd, bh);
            client_send(c, &bnd);
        }
        // A fullscreen or initially-maximized window takes the screen size when no explicit size is given.
        if (s->fullscreen || (maximized && width <= 0 && height <= 0))
            screen_size(c->comp, &width, &height);
        WlMsg m;
        msg_begin(&m, s->xdg_toplevel_id, 0); // xdg_toplevel.configure
        msg_i32(&m, width);
        msg_i32(&m, height);
        uint32_t states[4];
        size_t sc = 0;
        if (maximized) states[sc++] = 1; // XDG_TOPLEVEL_STATE_MAXIMIZED = 1
        if (s->fullscreen) states[sc++] = 2; // XDG_TOPLEVEL_STATE_FULLSCREEN = 2
        if (resizing)  states[sc++] = 3; // XDG_TOPLEVEL_STATE_RESIZING = 3
        if (activated) states[sc++] = 4; // XDG_TOPLEVEL_STATE_ACTIVATED = 4
        msg_array(&m, states, sc * sizeof(uint32_t));
        client_send(c, &m);
    } else if (s->xdg_popup_id) {
        WlMsg m;
        msg_begin(&m, s->xdg_popup_id, 0); // xdg_popup.configure
        msg_i32(&m, s->popup_rect.x);
        msg_i32(&m, s->popup_rect.y);
        msg_i32(&m, s->popup_rect.width);
        msg_i32(&m, s->popup_rect.height);
        client_send(c, &m);
    }
    uint32_t serial = 0;
    if (s->xdg_surface_id) {
        WlMsg m;
        msg_begin(&m, s->xdg_surface_id, 0); // xdg_surface.configure
        serial = ++c->comp->next_serial;
        msg_u32(&m, serial);
        client_send(c, &m);
    }
    s->xdg_configured = 1;
    return serial;
}

// WaylandOptions.debug of the compositor made last: a trace on stderr.
static int wl_debug;

static int wl_debug_enabled(void) { return wl_debug; }

static void send_registry_globals(WlClient *c, uint32_t reg_id) {
    static const struct { uint32_t name; const char *iface; uint32_t ver; } globals[] = {
        {GLOBAL_COMPOSITOR,    "wl_compositor",                 4},
        {GLOBAL_SHM,           "wl_shm",                        1},
        {GLOBAL_XDG_WM_BASE,   "xdg_wm_base",                   5},
        {GLOBAL_SEAT,          "wl_seat",                       8},
        {GLOBAL_OUTPUT,        "wl_output",                     3},
        {GLOBAL_SUBCOMP,       "wl_subcompositor",              1},
        {GLOBAL_DATA_MGR,      "wl_data_device_manager",        3},
        {GLOBAL_DECORATION,    "zxdg_decoration_manager_v1",    1},
        {GLOBAL_VIEWPORTER,    "wp_viewporter",                 1},
        {GLOBAL_FRACTIONAL_SCALE, "wp_fractional_scale_manager_v1", 1},
        {GLOBAL_TEXT_INPUT_V3, "zwp_text_input_manager_v3",     1},
        {GLOBAL_POINTER_CONSTRAINTS, "zwp_pointer_constraints_v1", 1},
        {GLOBAL_RELATIVE_POINTER, "zwp_relative_pointer_manager_v1", 1},
        {GLOBAL_DMABUF,        "zwp_linux_dmabuf_v1",           4},
        {GLOBAL_DRM,           "wl_drm",                        2},
        {GLOBAL_CURSOR_SHAPE,  "wp_cursor_shape_manager_v1",    1},
        {GLOBAL_POINTER_GESTURES, "zwp_pointer_gestures_v1",    1},
        {GLOBAL_LAYER_SHELL,   "zwlr_layer_shell_v1",           4},
        {GLOBAL_PRIMARY_SELECTION, "zwp_primary_selection_device_manager_v1", 1},
        {GLOBAL_XDG_ACTIVATION, "xdg_activation_v1",            1},
        {GLOBAL_TOPLEVEL_ICON, "xdg_toplevel_icon_manager_v1",  1},
        {GLOBAL_IDLE_INHIBIT,  "zwp_idle_inhibit_manager_v1",   1},
    };
    for (size_t i = 0; i < sizeof(globals) / sizeof(globals[0]); ++i) {
        WlMsg m;
        msg_begin(&m, reg_id, 0); // wl_registry.global
        msg_u32(&m, globals[i].name);
        msg_str(&m, globals[i].iface);
        msg_u32(&m, globals[i].ver);
        client_send(c, &m);
    }
}

// ============================================================================
// Surface Commit -> Present to HostDisplayHal
// ============================================================================

static WlSurface *surface_root(WlClient *c, WlSurface *s) {
    for (int depth = 0; depth < 8 && s && s->is_subsurface && s->parent_surface_id; ++depth) {
        WlObject *po = obj_find(c, s->parent_surface_id);
        if (!po || po->kind != OBJ_SURFACE || !po->data) break;
        s = po->data;
    }
    return s;
}

static int surface_buffer_region(const WlSurface *s, const WlBuffer *buf,
                                 int32_t scale, WlRect *region) {
    WlRect source = s->vp_source;
    if (!source.width) {
        *region = (WlRect){0, 0, buf->width, buf->height};
        return 1;
    }
    int64_t right = ((int64_t)source.x + source.width) * scale;
    int64_t bottom = ((int64_t)source.y + source.height) * scale;
    if (right > (int64_t)buf->width * 256 || bottom > (int64_t)buf->height * 256)
        return 0;
    int32_t x = (int32_t)((int64_t)source.x * scale / 256);
    int32_t y = (int32_t)((int64_t)source.y * scale / 256);
    *region = (WlRect){x, y, (int32_t)((right + 255) / 256) - x,
                            (int32_t)((bottom + 255) / 256) - y};
    return 1;
}

static int popup_axis_position(int32_t origin, int32_t span, int32_t size, int32_t offset,
                               int anchor, int gravity, int32_t *position) {
    int64_t point = (int64_t)origin + offset + (anchor + 1) * (int64_t)span / 2;
    point -= (1 - gravity) * (int64_t)size / 2;
    if (point < INT32_MIN || point > INT32_MAX) return 0;
    *position = (int32_t)point;
    return 1;
}

static int position_popup(const WlPositioner *pos, WlRect *rect) {
    // xdg_positioner anchor and gravity use the same nine directions.
    static const int8_t dx[] = {0, 0, 0, -1, 1, -1, -1, 1, 1};
    static const int8_t dy[] = {0, -1, 1, 0, 0, -1, 1, -1, 1};
    *rect = pos->size;
    return rect->width > 0 && rect->height > 0 &&
           pos->anchor_rect.width > 0 && pos->anchor_rect.height > 0 &&
           pos->anchor < sizeof(dx) && pos->gravity < sizeof(dx) &&
           popup_axis_position(pos->anchor_rect.x, pos->anchor_rect.width, rect->width, rect->x,
                               dx[pos->anchor], dx[pos->gravity], &rect->x) &&
           popup_axis_position(pos->anchor_rect.y, pos->anchor_rect.height, rect->height, rect->y,
                               dy[pos->anchor], dy[pos->gravity], &rect->y);
}

static HostPopupPlacement legacy_wine_popup(WlClient *c, const WlSurface *s,
                                             int32_t width, int32_t height) {
    if (!c->comp->legacy_wine_popups || !s->xdg_toplevel_id || !s->wine_app ||
        !s->title_set || s->title[0] || !c->popup_press.surface_id ||
        (uint32_t)(now_ms() - c->popup_press.time_ms) > 750u)
        return (HostPopupPlacement){0};

    WlObject *po = obj_find(c, c->popup_press.surface_id);
    WlSurface *parent = (po && po->kind == OBJ_SURFACE) ? po->data : NULL;
    if (!parent || !parent->has_window || parent->win_id != c->popup_press.win_id ||
        !parent->title[0] || strcmp(parent->app_id, s->app_id) ||
        width >= parent->width || height >= parent->height)
        return (HostPopupPlacement){0};

    // Old Wine sends these menus as toplevels and supplies no anchor coordinates.
    int32_t x = (int32_t)fmin(fmax(c->popup_press.x, 0), parent->width - width);
    int32_t y = (int32_t)fmin(fmax(c->popup_press.y, 0), parent->height - 1) + 4;
    c->popup_press.surface_id = 0;
    return (HostPopupPlacement){parent->win_id, x, y};
}

static int32_t geometry_inset(int32_t surface_size, int32_t geometry_size) {
    return geometry_size > 0 && geometry_size < surface_size ? surface_size - geometry_size : 0;
}

static int32_t content_size_limit(int32_t limit, int32_t inset) {
    if (!limit) return 0;
    return limit > INT32_MAX - inset ? INT32_MAX : limit + inset;
}

static HostWindowPolicy window_policy(const WlSurface *s) {
    int32_t x = geometry_inset(s->frame_width, s->geometry.width);
    int32_t y = geometry_inset(s->frame_height, s->geometry.height);
    HostWindowSizeLimits limits = s->size_limits;
    // The Win32 chrome handles input for Wine windows and can request xdg_toplevel.resize.
    return (HostWindowPolicy){
        .native_resize = s->xdg_toplevel_id && !s->wine_app,
        .limits = {content_size_limit(limits.min_width, x), content_size_limit(limits.min_height, y),
                   content_size_limit(limits.max_width, x), content_size_limit(limits.max_height, y)},
    };
}

static uint32_t configure_toplevel(WlClient *c, WlSurface *s, int32_t width, int32_t height) {
    int32_t x = geometry_inset(s->frame_width, s->geometry.width);
    int32_t y = geometry_inset(s->frame_height, s->geometry.height);
    if (width > 0) width = width > x ? width - x : 1;
    if (height > 0) height = height > y ? height - y : 1;
    return send_xdg_configure(c, s, width, height, s->activated, s->maximized, s->resizing);
}

static void activate(WlClient *c, WlSurface *s, int activated) {
    if (!s->xdg_toplevel_id || s->activated == activated) return;
    s->activated = activated;
    int sized = s->maximized || s->resizing;
    if (!s->minimized) configure_toplevel(c, s, sized ? s->width : 0, sized ? s->height : 0);
}

static void invalid_window_size_limits(WlClient *c, const WlSurface *s) {
    WlMsg error;
    msg_begin(&error, 1, 0); // wl_display.error
    msg_u32(&error, s->xdg_toplevel_id);
    msg_u32(&error, 2); // xdg_toplevel.error.invalid_size
    msg_str(&error, "Invalid toplevel size limits");
    client_send(c, &error);
}

// The text input that takes text: at most one of a client does.
static WlTextInput *enabled_text_input(WlClient *c) {
    for (size_t i = 0; i < c->text_input_count; ++i) {
        WlTextInput *ti = text_input_at(c, i);
        if (ti && ti->now.enabled) return ti;
    }
    return NULL;
}

static void report_caret(WlClient *c, const WlSurface *s, WlRect caret) {
    const HostDisplayHal *hal = &c->comp->hal;
    if (s && s->has_window && hal->win_set_ime_cursor_rect)
        hal->win_set_ime_cursor_rect(hal->ctx, s->win_id, caret.x, caret.y, caret.width, caret.height);
}

// Tells the host whether the window takes text, and then where its caret is, if it said so.
static void report_text_input(WlClient *c, const WlSurface *s) {
    const HostDisplayHal *hal = &c->comp->hal;
    if (!s || !s->has_window) return;
    const WlTextInput *ti = s->obj_id == c->keyboard_focus_surface ? enabled_text_input(c) : NULL;
    const WlTextState state = ti ? ti->now : (WlTextState){0};
    if (hal->win_set_text_input)
        hal->win_set_text_input(hal->ctx, s->win_id, state.enabled, state.hint, state.purpose);
    if (state.has_caret) report_caret(c, s, state.caret);
}

static void text_input_commit(WlClient *c, WlTextInput *ti) {
    const WlTextState old = ti->now;
    const WlTextInput *other = enabled_text_input(c);
    ti->commit_serial++;
    if (other && other != ti) ti->pending.enabled = 0; // the other has to be disabled first
    if (!ti->pending.enabled) ti->pending = (WlTextState){0};
    ti->now = ti->pending;
    if (!memcmp(&old, &ti->now, sizeof(old))) return;
    const WlSurface *s = surface_find(c, c->keyboard_focus_surface);
    // A caret that moved is no new field: the host would end a composition there.
    if (old.enabled == ti->now.enabled && old.hint == ti->now.hint && old.purpose == ti->now.purpose && ti->now.has_caret)
        report_caret(c, s, ti->now.caret);
    else report_text_input(c, s);
}

static void report_pointer_lock(WlClient *c, const WlSurface *s, int wanted) {
    if (s && s->has_window && c->comp->hal.win_set_pointer_lock)
        c->comp->hal.win_set_pointer_lock(c->comp->hal.ctx, s->win_id, wanted);
}

// The lock a client has or wants on `surface`, and its object in *out.
static WlConstraint *pointer_lock_of(WlClient *c, uint32_t surface, WlObject **out) {
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *object = &c->objects[i];
        WlConstraint *constraint = object->kind == OBJ_POINTER_CONSTRAINT ? object->data : NULL;
        if (!constraint || constraint->confine || object->aux_id != surface) continue;
        *out = object;
        return constraint;
    }
    return NULL;
}

// The client has the pointer no longer. One that asked for it once has to ask again.
static void pointer_unlocked(WlClient *c, WlObject *object) {
    WlConstraint *constraint = object->data;
    constraint->active = 0;
    WlMsg m;
    msg_begin(&m, object->id, 1); // zwp_locked_pointer_v1.unlocked
    client_send(c, &m);
    if (constraint->oneshot) object->aux_id = 0;
}

static void set_cursor_shape(WlClient *c, uint32_t shape) {
    WlSurface *s = surface_find(c, c->pointer_focus_surface ? c->pointer_focus_surface : c->keyboard_focus_surface);
    if (!s || s->cursor_shape == shape) return;
    s->cursor_shape = shape;
    if (s->has_window && c->comp->hal.win_set_cursor_shape)
        c->comp->hal.win_set_cursor_shape(c->comp->hal.ctx, s->win_id, shape);
}

// What the client wants for a window that the host has only now: made at last, or anew from a snapshot.
static void report_wishes(WlClient *c, const WlSurface *s) {
    WlObject *object;
    if (s->obj_id == c->keyboard_focus_surface && enabled_text_input(c)) report_text_input(c, s);
    if (pointer_lock_of(c, s->obj_id, &object)) report_pointer_lock(c, s, 1);
    if (s->cursor_shape != 1 && c->comp->hal.win_set_cursor_shape)
        c->comp->hal.win_set_cursor_shape(c->comp->hal.ctx, s->win_id, s->cursor_shape);
}

static void surface_commit(WlClient *c, WlSurface *s) {
    if (s->xdg_toplevel_id && !host_window_size_limits_valid(s->pending_size_limits)) {
        invalid_window_size_limits(c, s);
        return;
    }
    s->size_limits = s->pending_size_limits;
    if (!s->minimized) s->geometry = s->pending_geometry;
    uint32_t ack = s->pending_ack;
    int stale_resize = ack && s->resize_serial && (int32_t)(ack - s->resize_serial) < 0;
    s->pending_ack = 0;
    if (wl_debug_enabled()) {
        fprintf(stderr, "[wl] surface_commit surf=%u xdg=%d conf=%d has_buf=%d sub=%d parent=%u title='%s'\n",
                s->obj_id, s->is_xdg, s->xdg_configured, s->has_pending_buffer, s->is_subsurface,
                s->parent_surface_id, s->title);
    }
    // 1. xdg-shell initial handshake: notify output enter + empty commit triggers initial configure
    if (s->is_xdg && !s->xdg_configured) {
        for (size_t i = 0; i < c->output_count; ++i) {
            WlMsg ent;
            msg_begin(&ent, s->obj_id, 0); // wl_surface.enter(output)
            msg_u32(&ent, c->output_ids[i]);
            client_send(c, &ent);
        }
        send_xdg_configure(c, s, 0, 0, s->activated, s->maximized, 0);
    }
    if (s->layer_surface_id && !s->layer_configured) {
        for (size_t i = 0; i < c->output_count; ++i) {
            WlMsg ent;
            msg_begin(&ent, s->obj_id, 0); // wl_surface.enter(output)
            msg_u32(&ent, c->output_ids[i]);
            client_send(c, &ent);
        }
        WlMsg cfg;
        msg_begin(&cfg, s->layer_surface_id, 0); // zwlr_layer_surface_v1.configure(serial, width, height)
        msg_u32(&cfg, ++c->comp->next_serial);
        msg_u32(&cfg, s->layer_w);
        msg_u32(&cfg, s->layer_h);
        client_send(c, &cfg);
    }

    // 2. Present newly attached wl_shm buffer
    if (s->has_pending_buffer) {
        s->has_pending_buffer = 0;
        uint32_t buf_id = s->pending_buffer_id;
        s->pending_buffer_id = 0;
        if (s->is_subsurface && !buf_id) surface_hide_window(c, s);
        WlObject *bo = buf_id ? obj_find(c, buf_id) : NULL;
        if (bo && bo->kind == OBJ_BUFFER && bo->data) {
            WlBuffer *buf = bo->data;
            WlShmPool *pool = buf->pool;
            int child_window = s->is_subsurface && s->sub_desync;
            WlSurface *root = surface_root(c, s);
            WlSurface *target = s->is_subsurface && !child_window ? root : s;
            HostPopupPlacement popup = {0};
            if (child_window) {
                WlSurface *parent = surface_find(c, s->parent_surface_id);
                if (parent && parent->has_window)
                    popup = (HostPopupPlacement){parent->win_id, s->sub_x, s->sub_y};
            } else if (target && target->is_popup) {
                WlSurface *parent = surface_find(c, target->popup_parent_id);
                if (parent && parent->has_window)
                    popup = (HostPopupPlacement){parent->win_id, target->popup_rect.x, target->popup_rect.y};
            }
            if (wl_debug_enabled()) {
                fprintf(stderr, "[wl] commit surf=%u (sub=%d target=%u csd=%d scale=%d) buf=%u %dx%d stride=%d fmt=%u\n",
                        s->obj_id, s->is_subsurface, target ? target->obj_id : 0, target ? target->is_csd : 0,
                        s->buffer_scale, buf_id, buf->width, buf->height, buf->stride, buf->format);
            }
            int32_t scale = s->buffer_scale > 0 ? s->buffer_scale : 1;
            WlRect region;
            int is_gpu_buf = buf->gpu_resource != 0;
            int valid_shm = !is_gpu_buf && pool && pool->mapped &&
                buf->stride >= (int64_t)buf->width * 4 &&
                buf->offset >= 0 && (size_t)buf->offset <= pool->size &&
                (size_t)buf->height <= (pool->size - (size_t)buf->offset) / (size_t)buf->stride;
            // A client may commit a cursor buffer before assigning its cursor role.
            if (target && root && !root->minimized && (child_window || target->xdg_toplevel_id || target->xdg_popup_id || target->layer_surface_id) &&
                (!(child_window || target->is_popup) || popup.parent_id) &&
                !s->is_cursor && !target->is_cursor &&
                buf->width > 0 && buf->height > 0 && (is_gpu_buf || valid_shm) &&
                surface_buffer_region(s, buf, scale, &region)) {
                int32_t logical_w = s->vp_dst_w > 0 ? s->vp_dst_w : region.width / scale;
                int32_t logical_h = s->vp_dst_h > 0 ? s->vp_dst_h : region.height / scale;
                if (logical_w <= 0) logical_w = region.width;
                if (logical_h <= 0) logical_h = region.height;
                if (s->vp_dst_w > 0 && region.width >= s->vp_dst_w) {
                    int32_t derived = (int32_t)(((int64_t)region.width + s->vp_dst_w / 2) / s->vp_dst_w);
                    if (derived >= 1) scale = derived;
                }
                int frame_changed = target == s &&
                    (s->frame_width != logical_w || s->frame_height != logical_h || (ack && ack == s->resize_serial));
                if (target == s) {
                    s->frame_width = logical_w;
                    s->frame_height = logical_h;
                }
                int mapped = 0;
                if (!target->has_window) {
                    int is_toplevel_child = 0;
                    if (target == s && !popup.parent_id && s->toplevel_parent_id) {
                        WlObject *tpo = obj_find(c, s->toplevel_parent_id);
                        WlSurface *tp = (tpo && tpo->kind == OBJ_SURFACE) ? tpo->data : NULL;
                        if (tp && tp->has_window) {
                            popup = (HostPopupPlacement){ .parent_id = tp->win_id, .x = 0, .y = 0 };
                            is_toplevel_child = 1;
                        }
                    }
                    if (target == s && !popup.parent_id)
                        popup = legacy_wine_popup(c, s, logical_w, logical_h);
                    target->win_id = ++c->comp->next_win_id;
                    target->width = logical_w;
                    target->height = logical_h;
                    const char *title = target->title[0] ? target->title : "VMIA";
                    int borderless = (popup.parent_id && !is_toplevel_child) || target->is_csd;
                    target->host_policy = window_policy(target);
                    if (c->comp->hal.win_create &&
                        c->comp->hal.win_create(c->comp->hal.ctx, target->win_id, logical_w, logical_h,
                                                title, borderless, popup, target->host_policy) == 0) {
                        target->has_window = 1;
                        mapped = 1;
                        report_wishes(c, target);
                    }
                }
                if (target->has_window && frame_changed && !stale_resize && !s->resizing && !s->maximized &&
                    (s->width != logical_w || s->height != logical_h) && c->comp->hal.win_set_content_size) {
                    s->width = logical_w;
                    s->height = logical_h;
                    c->comp->hal.win_set_content_size(c->comp->hal.ctx, s->win_id, logical_w, logical_h);
                }
                if (target->has_window && is_gpu_buf && c->comp->hal.win_present_gpu) {
                    if (target == s || (logical_w >= target->width / 2 && logical_h >= target->height / 2)) {
                        int has_alpha = drm_format_has_alpha(buf->format);
                        free(target->last_pixels);
                        target->last_pixels = NULL;
                        target->last_gpu_res = buf->gpu_resource;
                        target->last_w = region.width;
                        target->last_h = region.height;
                        target->last_scale = scale;
                        target->last_alpha = has_alpha;
                        c->comp->hal.win_present_gpu(c->comp->hal.ctx, target->win_id, buf->gpu_resource,
                                                     region.width, region.height, scale, has_alpha);
                    }
                } else if (target->has_window && !is_gpu_buf &&
                           (c->comp->hal.win_present_argb_damage || c->comp->hal.win_present_argb)) {
                    if (target == s || (logical_w >= target->width / 2 && logical_h >= target->height / 2)) {
                        // Compute clamped buffer-space damage bounding box (union of damage_buffer + scaled damage)
                        int32_t dx = 0, dy = 0, dw = region.width, dh = region.height;
                        int same_size = (!mapped && target->last_pixels &&
                                         target->last_w == region.width && target->last_h == region.height);
                        if (same_size && (s->has_buf_damage || s->has_surf_damage)) {
                            int64_t x1 = region.width, y1 = region.height, x2 = 0, y2 = 0;
                            if (s->has_buf_damage) {
                                int64_t bx1 = (int64_t)s->buf_dmg_x1 - region.x;
                                int64_t by1 = (int64_t)s->buf_dmg_y1 - region.y;
                                int64_t bx2 = (int64_t)s->buf_dmg_x2 - region.x;
                                int64_t by2 = (int64_t)s->buf_dmg_y2 - region.y;
                                if (bx1 < x1) x1 = bx1;
                                if (by1 < y1) y1 = by1;
                                if (bx2 > x2) x2 = bx2;
                                if (by2 > y2) y2 = by2;
                            }
                            if (s->has_surf_damage) {
                                int64_t sx1 = (int64_t)s->surf_dmg_x1 * scale - region.x;
                                int64_t sy1 = (int64_t)s->surf_dmg_y1 * scale - region.y;
                                int64_t sx2 = (int64_t)s->surf_dmg_x2 * scale - region.x;
                                int64_t sy2 = (int64_t)s->surf_dmg_y2 * scale - region.y;
                                if (sx1 < x1) x1 = sx1;
                                if (sy1 < y1) y1 = sy1;
                                if (sx2 > x2) x2 = sx2;
                                if (sy2 > y2) y2 = sy2;
                            }
                            if (x1 < 0) x1 = 0;
                            if (y1 < 0) y1 = 0;
                            if (x2 > region.width) x2 = region.width;
                            if (y2 > region.height) y2 = region.height;
                            if (x2 > x1 && y2 > y1) {
                                dx = (int32_t)x1; dy = (int32_t)y1;
                                dw = (int32_t)(x2 - x1); dh = (int32_t)(y2 - y1);
                            }
                        }
                        size_t first = (size_t)buf->offset + (size_t)region.y * (size_t)buf->stride;
                        const WaylandIo *io = &c->comp->io;
                        if (io->fetch)
                            io->fetch(io->ctx, pool->file, first + (size_t)dy * (size_t)buf->stride,
                                      (size_t)dh * (size_t)buf->stride);
                        const uint8_t *pixels = (const uint8_t *)pool->mapped + first + (size_t)region.x * 4;
                        int has_alpha = (buf->format == 0); // ARGB8888=0, XRGB8888=1
                        if (c->comp->hal.win_present_argb_damage) {
                            c->comp->hal.win_present_argb_damage(c->comp->hal.ctx, target->win_id, pixels,
                                                                 region.width, region.height, buf->stride, scale,
                                                                 has_alpha, dx, dy, dw, dh);
                        } else {
                            c->comp->hal.win_present_argb(c->comp->hal.ctx, target->win_id, pixels,
                                                          region.width, region.height, buf->stride, scale, has_alpha);
                        }
                        size_t row_bytes = (size_t)region.width * 4u;
                        if (same_size) {
                            size_t dmg_bytes = (size_t)dw * 4u;
                            for (int32_t row = dy; row < dy + dh; ++row) {
                                memcpy(target->last_pixels + (size_t)row * row_bytes + (size_t)dx * 4u,
                                       pixels + (size_t)row * (size_t)buf->stride + (size_t)dx * 4u, dmg_bytes);
                            }
                            target->last_scale = scale;
                            target->last_alpha = has_alpha;
                        } else {
                            size_t frame_bytes = row_bytes * (size_t)region.height;
                            uint8_t *copy = realloc(target->last_pixels, frame_bytes ? frame_bytes : 1);
                            if (copy) {
                                for (int32_t row = 0; row < region.height; ++row)
                                    memcpy(copy + (size_t)row * row_bytes, pixels + (size_t)row * (size_t)buf->stride, row_bytes);
                                target->last_pixels = copy;
                                target->last_w = region.width;
                                target->last_h = region.height;
                                target->last_stride = (int32_t)row_bytes;
                                target->last_scale = scale;
                                target->last_alpha = has_alpha;
                            }
                        }
                    }
                }
                s->has_buf_damage = 0;
                s->has_surf_damage = 0;
                if (mapped && target->fullscreen && c->comp->hal.win_set_fullscreen)
                    c->comp->hal.win_set_fullscreen(c->comp->hal.ctx, target->win_id, 1);
                if (mapped && target->maximized && c->comp->hal.win_set_maximized)
                    c->comp->hal.win_set_maximized(c->comp->hal.ctx, target->win_id, 1);
                if (mapped && target->minimize_on_map && c->comp->hal.win_minimize) {
                    target->minimize_on_map = 0;
                    target->minimized = 1;
                    c->comp->hal.win_minimize(c->comp->hal.ctx, target->win_id);
                }
            }
            // Immediately release buffer since HAL snapshots/copies pixels synchronously.
            WlMsg rel;
            msg_begin(&rel, buf_id, 0); // wl_buffer.release
            client_send(c, &rel);
        }
    }

    // Subsurface position belongs to the parent's committed state, including in desync mode.
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *object = &c->objects[i];
        WlSurface *child = object->kind == OBJ_SURFACE ? object->data : NULL;
        if (!child || child->parent_surface_id != s->obj_id ||
            (child->sub_x == child->sub_pending_x && child->sub_y == child->sub_pending_y)) continue;
        child->sub_x = child->sub_pending_x;
        child->sub_y = child->sub_pending_y;
        if (child->has_window && c->comp->hal.win_set_position)
            c->comp->hal.win_set_position(c->comp->hal.ctx, child->win_id, child->sub_x, child->sub_y);
    }

    if (s->has_window && c->comp->hal.win_set_policy) {
        HostWindowPolicy policy = window_policy(s);
        if (memcmp(&policy, &s->host_policy, sizeof(policy)) != 0) {
            s->host_policy = policy;
            c->comp->hal.win_set_policy(c->comp->hal.ctx, s->win_id, policy);
        }
    }

    // 3. Pace wl_surface.frame callback to max ~120Hz (8ms) so Chromium's 60Hz BeginFrame
    // never drops to 30fps while still preventing unbounded spin.
    if (s->pending_frame_cb) {
        uint32_t t = now_ms();
        if (s->last_frame_ms == 0 || (uint32_t)(t - s->last_frame_ms) >= 8u) {
            uint32_t cb = s->pending_frame_cb;
            s->pending_frame_cb = 0;
            s->last_frame_ms = t;
            send_callback_done(c, cb, t);
        }
    }
}

// ============================================================================
// Selections: the clipboard and the primary selection
// ============================================================================

static void clip_read_reset(WaylandCompositor *comp) {
    WlClipRead *cr = &comp->clip_read;
    if (cr->file >= 0) comp->io.close(comp->io.ctx, cr->file);
    free(cr->buf);
    *cr = (WlClipRead){.file = -1};
}

// Writes what the pipe takes now. 1 when there is no more to do: it is all there, or nobody reads it.
static int paste_some(WaylandCompositor *comp, WlPaste *paste) {
    while (paste->done < paste->size) {
        int64_t n = comp->io.write(comp->io.ctx, paste->file, paste->bytes + paste->done, paste->size - paste->done);
        if (n == WAYLAND_IO_AGAIN) return 0;
        if (n <= 0) break;
        paste->done += (size_t)n;
    }
    return 1;
}

static void paste_free(WaylandCompositor *comp, WlPaste *paste) {
    comp->io.close(comp->io.ctx, paste->file);
    free(paste->bytes);
    free(paste);
}

static void continue_pastes(WaylandCompositor *comp) {
    for (WlPaste **at = &comp->pastes; *at;) {
        WlPaste *paste = *at;
        if (!paste_some(comp, paste)) {
            at = &paste->next;
            continue;
        }
        *at = paste->next;
        paste_free(comp, paste);
    }
}

// `size` bytes (the paste's from now on, or NULL) into `file`, which is closed after them.
static void start_paste(WaylandCompositor *comp, int64_t file, char *bytes, size_t size) {
    WlPaste *paste = bytes ? malloc(sizeof(*paste)) : NULL;
    if (!paste) {
        free(bytes);
        comp->io.close(comp->io.ctx, file);
        return;
    }
    *paste = (WlPaste){.next = comp->pastes, .file = file, .bytes = bytes, .size = size};
    comp->pastes = paste;
    continue_pastes(comp);
}

static void source_offer(WlDataSource *source, const char *mime) {
    if (source && source->mime_count < WL_SOURCE_MIMES && (source->mimes[source->mime_count] = strdup(mime)))
        source->mime_count++;
}

static WlDataSource *source_find(WlClient *c, uint32_t id) {
    WlObject *object = obj_find(c, id);
    return object && (object->kind == OBJ_DATA_SOURCE || object->kind == OBJ_PRIMARY_SELECTION_SOURCE) ? object->data
                                                                                                       : NULL;
}

static const char *source_kind(const WlDataSource *source, const char *mime) {
    for (size_t i = 0; i < source->mime_count; ++i)
        if (!strcmp(source->mimes[i], mime)) return source->mimes[i];
    return NULL;
}

// The source is asked for its selection as `mime`, into `file`. One whose client takes no more now writes
// nothing: who pastes finds it empty, and neither is made to wait.
static void source_send(WlClient *owner, uint32_t source, const char *mime, int64_t file) {
    const WlObject *object = obj_find(owner, source);
    client_flush(owner);
    if (!object || owner->out_len) return;
    WlMsg m;
    msg_begin(&m, source, object->kind == OBJ_DATA_SOURCE ? 1 : 0); // wl_data_source.send(mime_type, fd)
    msg_str(&m, mime);
    client_send_with_fd(owner, &m, file);
}

static WlClient *keyboard_client(WaylandCompositor *comp) {
    for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
        WlClient *c = comp->clients[i];
        if (c && !c->dead && c->keyboard_focus_surface) return c;
    }
    return NULL;
}

static const char *const host_kinds[] = {"text/plain;charset=utf-8", "UTF8_STRING", "text/plain", "image/png"};
enum { HOST_TEXT_KINDS = 3, HOST_KINDS = 4 };

// The kinds a selection has now: *count of them.
static const char *const *selection_kinds(WaylandCompositor *comp, const WlSelection *selection, size_t *count) {
    *count = 0;
    if (selection->owner) {
        const WlDataSource *source = source_find(selection->owner, selection->source);
        if (source) *count = source->mime_count;
        return source ? (const char *const *)source->mimes : NULL;
    }
    if (!selection->host) return NULL;
    const HostDisplayHal *hal = &comp->hal;
    size_t text = 0, png = 0;
    if (hal->clipboard_get_text) free(hal->clipboard_get_text(hal->ctx, &text));
    if (hal->clipboard_get_mime) free(hal->clipboard_get_mime(hal->ctx, "image/png", &png));
    size_t first = text ? 0 : HOST_TEXT_KINDS;
    *count = (png ? HOST_KINDS : HOST_TEXT_KINDS) - first;
    return host_kinds + first;
}

// Tells a client's device what a selection is now. Only the client with the keyboard is told, its own selection
// too: a program may paste what it copied itself from the offer, as it pastes everything else.
static void offer_selection(WlClient *c, int which, uint32_t device) {
    WaylandCompositor *comp = c->comp;
    const WlSelection *selection = &comp->selections[which];
    const int primary = which == SELECTION_PRIMARY;
    size_t count;
    const char *const *kinds = selection_kinds(comp, selection, &count);
    uint32_t offer = 0;
    WlMsg m;
    if (count) {
        offer = 0xff000000u + (c->next_server_id++);
        WlObject *object = obj_add(c, offer, primary ? OBJ_PRIMARY_SELECTION_OFFER : OBJ_DATA_OFFER,
                                   primary ? 1 : 3, NULL);
        if (!object) return;
        object->aux_id = selection->serial;
        msg_begin(&m, device, 0); // wl_data_device.data_offer(new_id), and the primary device's
        msg_u32(&m, offer);
        client_send(c, &m);
        for (size_t i = 0; i < count; ++i) {
            msg_begin(&m, offer, 0); // wl_data_offer.offer(mime_type), and the primary offer's
            msg_str(&m, kinds[i]);
            client_send(c, &m);
        }
    }
    msg_begin(&m, device, primary ? 1 : 5); // selection(offer or none)
    msg_u32(&m, offer);
    client_send(c, &m);
}

static void offer_to(WlClient *c, int which) {
    const int primary = which == SELECTION_PRIMARY;
    const size_t count = primary ? c->primary_device_count : c->data_device_count;
    for (size_t i = 0; i < count; ++i)
        offer_selection(c, which, primary ? c->primary_device_ids[i] : c->data_device_ids[i]);
}

static void set_selection(WaylandCompositor *comp, int which, WlClient *owner, uint32_t source, int host) {
    WlSelection *selection = &comp->selections[which];
    const WlSelection old = *selection;
    *selection = (WlSelection){.owner = owner, .source = source, .host = host, .serial = ++comp->next_serial};
    if (old.owner && (old.owner != owner || old.source != source)) {
        WlMsg m;
        msg_begin(&m, old.source, which == SELECTION_PRIMARY ? 1 : 2); // cancelled
        client_send(old.owner, &m);
        client_flush(old.owner);
    }
    WlClient *c = keyboard_client(comp);
    if (!c) return;
    offer_to(c, which);
    client_flush(c);
}

// A source that is destroyed is no selection any more; what the host has of it stays.
static void source_gone(WlClient *c, uint32_t source) {
    for (int which = 0; which < SELECTIONS; ++which) {
        WlSelection *selection = &c->comp->selections[which];
        if (selection->owner != c || selection->source != source) continue;
        selection->owner = NULL; // it needs no telling
        set_selection(c->comp, which, NULL, 0, selection->host);
    }
}

// wl_data_device.set_selection, and the primary device's.
static void client_sets_selection(WlClient *c, int which, uint32_t id) {
    WaylandCompositor *comp = c->comp;
    const WlDataSource *source = id ? source_find(c, id) : NULL;
    if (id && !source) return;
    set_selection(comp, which, source ? c : NULL, source ? id : 0, 0);
    if (which == SELECTION_PRIMARY) return;
    // The host's clipboard has its text or, without any, its picture.
    clip_read_reset(comp);
    if (!source) return;
    const char *kind = NULL;
    size_t i = comp->hal.clipboard_set_text ? 0 : HOST_TEXT_KINDS;
    const size_t end = comp->hal.clipboard_set_mime ? HOST_KINDS : HOST_TEXT_KINDS;
    for (; i < end && !kind; ++i) kind = source_kind(source, host_kinds[i]);
    int64_t ends[2];
    if (!kind || comp->io.pipe(comp->io.ctx, ends) != 0) return;
    comp->clip_read = (WlClipRead){.file = ends[0], .png = !strcmp(kind, "image/png")};
    source_send(c, id, kind, ends[1]);
    comp->io.close(comp->io.ctx, ends[1]);
}

// A client pastes what it was offered as `mime` into `file`.
static void receive_selection(WlClient *c, const WlObject *offer, int which, const char *mime, int64_t file) {
    WaylandCompositor *comp = c->comp;
    const WlSelection *selection = &comp->selections[which];
    const HostDisplayHal *hal = &comp->hal;
    const int valid = offer->aux_id == selection->serial;
    char *bytes = NULL;
    size_t size = 0;
    if (valid && selection->owner) source_send(selection->owner, selection->source, mime, file);
    else if (valid && selection->host && !strcmp(mime, "image/png"))
        bytes = hal->clipboard_get_mime ? hal->clipboard_get_mime(hal->ctx, mime, &size) : NULL;
    else if (valid && selection->host)
        bytes = hal->clipboard_get_text ? hal->clipboard_get_text(hal->ctx, &size) : NULL;
    start_paste(comp, file, bytes, size);
}

// What the owner wrote for the host's clipboard, once it is whole.
static void read_clipboard(WaylandCompositor *comp) {
    enum { MOST = 16 << 20 }; // more is not copied to the host
    WlClipRead *cr = &comp->clip_read;
    while (cr->file >= 0) {
        if (cr->len == cr->cap) {
            size_t capacity = cr->cap ? cr->cap * 2 : 8192;
            char *grown = capacity <= MOST ? realloc(cr->buf, capacity) : NULL;
            if (!grown) {
                clip_read_reset(comp);
                return;
            }
            cr->buf = grown;
            cr->cap = capacity;
        }
        int64_t n = comp->io.read(comp->io.ctx, cr->file, cr->buf + cr->len, cr->cap - cr->len);
        if (n == WAYLAND_IO_AGAIN) return;
        if (n > 0) {
            cr->len += (size_t)n;
            continue;
        }
        if (n == 0 && cr->len) {
            WlSelection *selection = &comp->selections[SELECTION_CLIPBOARD];
            if (cr->png) comp->hal.clipboard_set_mime(comp->hal.ctx, "image/png", cr->buf, cr->len);
            else comp->hal.clipboard_set_text(comp->hal.ctx, cr->buf, cr->len);
            selection->host = 1;
            if (!selection->owner) set_selection(comp, SELECTION_CLIPBOARD, NULL, 0, 1); // it wrote, and went
        }
        clip_read_reset(comp);
    }
}

// ============================================================================
// Request Dispatcher
// ============================================================================

static void handle_request(WlClient *c, uint32_t obj_id, uint16_t opcode, const uint8_t *payload, size_t len) {
    WlObject *o = obj_find(c, obj_id);
    if (!o) {
        if (wl_debug_enabled())
            fprintf(stderr, "[wl] UNKNOWN obj=%u op=%u len=%zu\n", obj_id, opcode, len);
        return;
    }
    if (wl_debug_enabled() && o->kind != OBJ_DISPLAY && o->kind != OBJ_REGISTRY)
        fprintf(stderr, "[wl] req conn=%lld obj=%u kind=%d op=%u len=%zu\n", (long long)c->conn, obj_id, (int)o->kind, opcode, len);
    WlReader r = {.p = payload, .end = payload + len};

    switch (o->kind) {
    case OBJ_DISPLAY:
        if (opcode == 0) { // sync(new_id callback)
            uint32_t cb_id;
            if (rd_u32(&r, &cb_id) == 0) {
                obj_add(c, cb_id, OBJ_CALLBACK, 1, NULL);
                send_callback_done(c, cb_id, ++c->comp->next_serial);
            }
        } else if (opcode == 1) { // get_registry(new_id registry)
            uint32_t reg_id;
            if (rd_u32(&r, &reg_id) == 0) {
                obj_add(c, reg_id, OBJ_REGISTRY, 1, NULL);
                send_registry_globals(c, reg_id);
            }
        }
        break;

    case OBJ_REGISTRY:
        if (opcode == 0) { // bind(uint name, string iface, uint ver, new_id id)
            uint32_t name, ver, new_id;
            char iface[128];
            if (rd_u32(&r, &name) || rd_str(&r, iface, sizeof(iface)) ||
                rd_u32(&r, &ver) || rd_u32(&r, &new_id)) break;
            if (!strcmp(iface, "wl_compositor")) {
                obj_add(c, new_id, OBJ_COMPOSITOR, ver, NULL);
            } else if (!strcmp(iface, "wl_shm")) {
                obj_add(c, new_id, OBJ_SHM, ver, NULL);
                WlMsg m;
                msg_begin(&m, new_id, 0); msg_u32(&m, 0); client_send(c, &m); // ARGB8888
                msg_begin(&m, new_id, 0); msg_u32(&m, 1); client_send(c, &m); // XRGB8888
            } else if (!strcmp(iface, "xdg_wm_base")) {
                obj_add(c, new_id, OBJ_XDG_WM_BASE, ver, NULL);
            } else if (!strcmp(iface, "wl_seat")) {
                obj_add(c, new_id, OBJ_SEAT, ver, NULL);
                WlMsg m;
                msg_begin(&m, new_id, 0); msg_u32(&m, 3u); client_send(c, &m); // POINTER | KEYBOARD
                if (ver >= 2) {
                    msg_begin(&m, new_id, 1); msg_str(&m, "seat0"); client_send(c, &m);
                }
            } else if (!strcmp(iface, "wl_output")) {
                obj_add(c, new_id, OBJ_OUTPUT, ver, NULL);
                if (c->output_count < 4) c->output_ids[c->output_count++] = new_id;
                int32_t sw, sh;
                screen_size(c->comp, &sw, &sh);
                int32_t scale = c->comp->hal.get_scale ? c->comp->hal.get_scale(c->comp->hal.ctx) : 1;
                if (scale < 1) scale = 1;
                // Report physical dimensions matching exact 96 * scale DPI so both scale-aware
                // and physical-DPI-aware clients (e.g. foot dpi-aware=yes) render at true Retina size.
                int32_t phys_w = (sw * 254 + 480) / 960;
                int32_t phys_h = (sh * 254 + 480) / 960;
                if (phys_w < 1) phys_w = 1;
                if (phys_h < 1) phys_h = 1;
                WlMsg m;
                msg_begin(&m, new_id, 0); // geometry
                msg_i32(&m, 0); msg_i32(&m, 0);
                msg_i32(&m, phys_w); msg_i32(&m, phys_h);
                msg_i32(&m, 0); msg_str(&m, "VMIA"); msg_str(&m, "Native Display"); msg_i32(&m, 0);
                client_send(c, &m);
                msg_begin(&m, new_id, 1); // mode
                msg_u32(&m, 3u); msg_i32(&m, sw * scale); msg_i32(&m, sh * scale); msg_i32(&m, 60000);
                client_send(c, &m);
                if (ver >= 2) {
                    msg_begin(&m, new_id, 3); msg_i32(&m, scale); client_send(c, &m); // scale
                    msg_begin(&m, new_id, 2); client_send(c, &m); // done
                }
            } else if (!strcmp(iface, "wl_subcompositor")) {
                obj_add(c, new_id, OBJ_SUBCOMPOSITOR, ver, NULL);
            } else if (!strcmp(iface, "wl_data_device_manager")) {
                obj_add(c, new_id, OBJ_DATA_MGR, ver, NULL);
            } else if (!strcmp(iface, "zxdg_decoration_manager_v1")) {
                obj_add(c, new_id, OBJ_DECORATION_MGR, ver, NULL);
            } else if (!strcmp(iface, "wp_viewporter")) {
                obj_add(c, new_id, OBJ_VIEWPORTER, ver, NULL);
            } else if (!strcmp(iface, "wp_fractional_scale_manager_v1")) {
                obj_add(c, new_id, OBJ_FRACTIONAL_SCALE_MGR, ver, NULL);
            } else if (!strcmp(iface, "zwp_text_input_manager_v3")) {
                obj_add(c, new_id, OBJ_TEXT_INPUT_MGR_V3, ver, NULL);
            } else if (!strcmp(iface, "zwp_linux_dmabuf_v1")) {
                obj_add(c, new_id, OBJ_DMABUF, ver, NULL);
                for (size_t fi = 0; fi < DMABUF_FORMATS; ++fi) {
                    WlMsg m;
                    msg_begin(&m, new_id, 0); msg_u32(&m, dmabuf_formats[fi].format); client_send(c, &m); // format
                    if (ver >= 3) {
                        msg_begin(&m, new_id, 1); msg_u32(&m, dmabuf_formats[fi].format); msg_u32(&m, 0); msg_u32(&m, 0);
                        client_send(c, &m); // modifier (LINEAR = 0)
                    }
                }
            } else if (!strcmp(iface, "wl_drm")) {
                obj_add(c, new_id, OBJ_WL_DRM, ver, NULL);
                WlMsg m;
                msg_begin(&m, new_id, 0); msg_str(&m, "/dev/dri/renderD128"); client_send(c, &m); // device
                msg_begin(&m, new_id, 1); msg_u32(&m, DRM_ARGB8888); client_send(c, &m);
                msg_begin(&m, new_id, 1); msg_u32(&m, DRM_XRGB8888); client_send(c, &m);
                if (ver >= 2) {
                    msg_begin(&m, new_id, 3); msg_u32(&m, 1u); client_send(c, &m); // capabilities: PRIME
                }
            } else if (name == GLOBAL_POINTER_CONSTRAINTS && ver == 1 &&
                       !strcmp(iface, "zwp_pointer_constraints_v1")) {
                obj_add(c, new_id, OBJ_POINTER_CONSTRAINTS, 1, NULL);
            } else if (name == GLOBAL_RELATIVE_POINTER && ver == 1 &&
                       !strcmp(iface, "zwp_relative_pointer_manager_v1")) {
                obj_add(c, new_id, OBJ_RELATIVE_POINTER_MGR, 1, NULL);
            } else if (name == GLOBAL_CURSOR_SHAPE && ver == 1 &&
                       !strcmp(iface, "wp_cursor_shape_manager_v1")) {
                obj_add(c, new_id, OBJ_CURSOR_SHAPE_MGR, 1, NULL);
            } else if (name == GLOBAL_POINTER_GESTURES && ver == 1 &&
                       !strcmp(iface, "zwp_pointer_gestures_v1")) {
                obj_add(c, new_id, OBJ_POINTER_GESTURES, 1, NULL);
            } else if (name == GLOBAL_LAYER_SHELL && !strcmp(iface, "zwlr_layer_shell_v1")) {
                obj_add(c, new_id, OBJ_LAYER_SHELL, ver > 4 ? 4 : ver, NULL);
            } else if (name == GLOBAL_PRIMARY_SELECTION && ver == 1 &&
                       !strcmp(iface, "zwp_primary_selection_device_manager_v1")) {
                obj_add(c, new_id, OBJ_PRIMARY_SELECTION_MGR, 1, NULL);
            } else if (name == GLOBAL_XDG_ACTIVATION && ver == 1 &&
                       !strcmp(iface, "xdg_activation_v1")) {
                obj_add(c, new_id, OBJ_XDG_ACTIVATION, 1, NULL);
            } else if (name == GLOBAL_TOPLEVEL_ICON && ver == 1 &&
                       !strcmp(iface, "xdg_toplevel_icon_manager_v1")) {
                obj_add(c, new_id, OBJ_TOPLEVEL_ICON_MGR, 1, NULL);
                WlMsg m;
                msg_begin(&m, new_id, 0); msg_i32(&m, 32); client_send(c, &m); // icon_size(32)
                msg_begin(&m, new_id, 1); client_send(c, &m);                  // done()
            } else if (name == GLOBAL_IDLE_INHIBIT && ver == 1 &&
                       !strcmp(iface, "zwp_idle_inhibit_manager_v1")) {
                obj_add(c, new_id, OBJ_IDLE_INHIBIT_MGR, 1, NULL);
            }
            if (wl_debug_enabled())
                fprintf(stderr, "[wl] bind %s v%u -> id=%u\n", iface, ver, new_id);
        }
        break;

    case OBJ_COMPOSITOR:
        if (opcode == 0) { // create_surface(new_id)
            uint32_t sid;
            if (rd_u32(&r, &sid) == 0) {
                WlSurface *s = calloc(1, sizeof(*s));
                if (s) {
                    s->obj_id = sid;
                    s->buffer_scale = 1;
                    s->cursor_shape = 1;
                    if (!obj_add(c, sid, OBJ_SURFACE, o->version, s)) free(s); // id 0, or the table is full
                }
            }
        } else if (opcode == 1) { // create_region(new_id)
            uint32_t rid;
            if (rd_u32(&r, &rid) == 0) obj_add(c, rid, OBJ_REGION, 1, NULL);
        }
        break;

    case OBJ_REGION:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_DMABUF:
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // create_params(new_id)
            uint32_t pid;
            if (rd_u32(&r, &pid) == 0) {
                WlDmabufParams *p = calloc(1, sizeof(*p));
                if (p && !obj_add(c, pid, OBJ_DMABUF_PARAMS, o->version, p)) free(p);
            }
        } else if (opcode == 2 || opcode == 3) { // get_default_feedback(new_id) / get_surface_feedback(new_id, surface)
            uint32_t fid = 0, sid = 0;
            if (rd_u32(&r, &fid) == 0 && (opcode == 2 || rd_u32(&r, &sid) == 0)) {
                if (obj_add(c, fid, OBJ_DMABUF_FEEDBACK, o->version, NULL)) {
                    uint64_t dev_id = (226ull << 8) | 128ull; // Linux dev_t for /dev/dri/renderD128
                    WlMsg m;
                    if (c->comp->dmabuf_table_fd >= 0) {
                        msg_begin(&m, fid, 1); // zwp_linux_dmabuf_feedback_v1.format_table(fd, size)
                        msg_u32(&m, c->comp->dmabuf_table_size);
                        client_send_with_fd(c, &m, c->comp->dmabuf_table_fd);
                    }
                    msg_begin(&m, fid, 2); // zwp_linux_dmabuf_feedback_v1.main_device
                    msg_array(&m, &dev_id, sizeof(dev_id));
                    client_send(c, &m);
                    msg_begin(&m, fid, 4); // zwp_linux_dmabuf_feedback_v1.tranche_target_device
                    msg_array(&m, &dev_id, sizeof(dev_id));
                    client_send(c, &m);
                    uint16_t idxs[DMABUF_FORMATS];
                    for (size_t fi = 0; fi < DMABUF_FORMATS; ++fi) idxs[fi] = (uint16_t)fi;
                    msg_begin(&m, fid, 5); // zwp_linux_dmabuf_feedback_v1.tranche_formats
                    msg_array(&m, idxs, sizeof(idxs));
                    client_send(c, &m);
                    msg_begin(&m, fid, 6); // zwp_linux_dmabuf_feedback_v1.tranche_flags
                    msg_u32(&m, 0u);
                    client_send(c, &m);
                    msg_begin(&m, fid, 3); // zwp_linux_dmabuf_feedback_v1.tranche_done
                    client_send(c, &m);
                    msg_begin(&m, fid, 0); // zwp_linux_dmabuf_feedback_v1.done
                    client_send(c, &m);
                }
            }
        }
        break;

    case OBJ_DMABUF_FEEDBACK:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_WL_DRM:
        if (opcode == 0) { // authenticate(uint magic)
            uint32_t magic;
            if (rd_u32(&r, &magic) == 0) {
                WlMsg m;
                msg_begin(&m, obj_id, 2); // wl_drm.authenticated
                client_send(c, &m);
            }
        }
        break;

    case OBJ_DMABUF_PARAMS: {
        WlDmabufParams *p = o->data;
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // add(fd, uint plane_idx, uint offset, uint stride, uint mod_hi, uint mod_lo)
            uint32_t plane_idx, offset, stride, mod_hi, mod_lo;
            int64_t fd = client_pop_fd(c);
            if (rd_u32(&r, &plane_idx) == 0 && rd_u32(&r, &offset) == 0 && rd_u32(&r, &stride) == 0 &&
                rd_u32(&r, &mod_hi) == 0 && rd_u32(&r, &mod_lo) == 0 && fd >= 0 && p && plane_idx == 0) {
                const WaylandIo *io = &c->comp->io;
                if (io->dmabuf_resource) p->gpu_resource = io->dmabuf_resource(io->ctx, fd);
                p->offset = (int32_t)offset;
                p->stride = (int32_t)stride;
            }
            if (fd >= 0) c->comp->io.close(c->comp->io.ctx, fd);
        } else if (opcode == 3) { // create_immed(new_id buffer_id, int width, int height, uint format, uint flags)
            uint32_t bid, fmt, flags;
            int32_t w, h;
            if (p && rd_u32(&r, &bid) == 0 && rd_i32(&r, &w) == 0 && rd_i32(&r, &h) == 0 &&
                rd_u32(&r, &fmt) == 0 && rd_u32(&r, &flags) == 0 && w > 0 && h > 0 && p->gpu_resource) {
                WlBuffer *buf = calloc(1, sizeof(*buf));
                if (buf) {
                    buf->gpu_resource = p->gpu_resource;
                    buf->width = w;
                    buf->height = h;
                    buf->stride = p->stride ? p->stride : w * 4;
                    buf->offset = p->offset;
                    buf->format = fmt;
                    buf->obj_id = bid;
                    if (!obj_add(c, bid, OBJ_BUFFER, 1, buf)) free(buf); // the params keep their resource
                }
            }
        }
        break;
    }

    case OBJ_SHM:
        if (opcode == 0) { // create_pool(new_id, fd, int size)
            uint32_t pid;
            int32_t size;
            int64_t fd = client_pop_fd(c);
            const WaylandIo *io = &c->comp->io;
            if (wl_debug_enabled())
                fprintf(stderr, "[wl] create_pool id=%u fd=%lld size=%d\n",
                        (r.end - r.p >= 4) ? *(const uint32_t *)r.p : 0u, (long long)fd,
                        (r.end - r.p >= 8) ? *(const int32_t *)(r.p + 4) : -1);
            if (rd_u32(&r, &pid) || rd_i32(&r, &size) || fd < 0 || size <= 0) {
                if (fd >= 0) io->close(io->ctx, fd);
                break;
            }
            const void *mapped = io->map(io->ctx, fd, (size_t)size);
            if (!mapped) { io->close(io->ctx, fd); break; }
            WlShmPool *pool = calloc(1, sizeof(*pool));
            if (!pool) { io->unmap(io->ctx, mapped, (size_t)size); io->close(io->ctx, fd); break; }
            pool->file = fd;
            pool->mapped = mapped;
            pool->size = (size_t)size;
            pool->refcount = 1;
            if (!obj_add(c, pid, OBJ_SHM_POOL, 1, pool)) shm_pool_unref(c->comp, pool);
        }
        break;

    case OBJ_SHM_POOL: {
        WlShmPool *pool = o->data;
        if (opcode == 0) { // create_buffer(new_id, offset, w, h, stride, format)
            uint32_t bid, fmt;
            int32_t off, w, h, stride;
            if (rd_u32(&r, &bid) || rd_i32(&r, &off) || rd_i32(&r, &w) ||
                rd_i32(&r, &h) || rd_i32(&r, &stride) || rd_u32(&r, &fmt) || !pool) break;
            WlBuffer *buf = calloc(1, sizeof(*buf));
            if (!buf) break;
            pool->refcount++;
            buf->pool = pool;
            buf->offset = off;
            buf->width = w;
            buf->height = h;
            buf->stride = stride;
            buf->format = fmt;
            buf->obj_id = bid;
            if (!obj_add(c, bid, OBJ_BUFFER, 1, buf)) {
                shm_pool_unref(c->comp, pool);
                free(buf);
            }
        } else if (opcode == 1) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 2) { // resize(int size)
            int32_t new_size;
            if (rd_i32(&r, &new_size) == 0 && pool && new_size > 0 && (size_t)new_size > pool->size) {
                const WaylandIo *io = &c->comp->io;
                const void *nm = io->map(io->ctx, pool->file, (size_t)new_size);
                if (nm) {
                    io->unmap(io->ctx, pool->mapped, pool->size);
                    pool->mapped = nm;
                    pool->size = (size_t)new_size;
                }
            }
        }
        break;
    }

    case OBJ_BUFFER:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_SURFACE: {
        WlSurface *s = o->data;
        if (!s) break;
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // attach(buffer, x, y)
            uint32_t bid;
            int32_t x, y;
            if (rd_u32(&r, &bid) == 0 && rd_i32(&r, &x) == 0 && rd_i32(&r, &y) == 0) {
                s->pending_buffer_id = bid;
                s->has_pending_buffer = 1;
            }
        } else if (opcode == 2) { // damage(x, y, width, height) in surface coordinates
            int32_t x, y, w, h;
            if (rd_i32(&r, &x) == 0 && rd_i32(&r, &y) == 0 && rd_i32(&r, &w) == 0 && rd_i32(&r, &h) == 0 && w > 0 && h > 0) {
                int64_t x2 = (int64_t)x + (int64_t)w;
                int64_t y2 = (int64_t)y + (int64_t)h;
                int32_t cx2 = x2 > 0x3fffffff ? 0x3fffffff : (int32_t)x2;
                int32_t cy2 = y2 > 0x3fffffff ? 0x3fffffff : (int32_t)y2;
                if (!s->has_surf_damage) {
                    s->surf_dmg_x1 = x; s->surf_dmg_y1 = y; s->surf_dmg_x2 = cx2; s->surf_dmg_y2 = cy2;
                    s->has_surf_damage = 1;
                } else {
                    if (x < s->surf_dmg_x1) s->surf_dmg_x1 = x;
                    if (y < s->surf_dmg_y1) s->surf_dmg_y1 = y;
                    if (cx2 > s->surf_dmg_x2) s->surf_dmg_x2 = cx2;
                    if (cy2 > s->surf_dmg_y2) s->surf_dmg_y2 = cy2;
                }
            }
        } else if (opcode == 9) { // damage_buffer(x, y, width, height) in buffer coordinates
            int32_t x, y, w, h;
            if (rd_i32(&r, &x) == 0 && rd_i32(&r, &y) == 0 && rd_i32(&r, &w) == 0 && rd_i32(&r, &h) == 0 && w > 0 && h > 0) {
                int64_t x2 = (int64_t)x + (int64_t)w;
                int64_t y2 = (int64_t)y + (int64_t)h;
                int32_t cx2 = x2 > 0x3fffffff ? 0x3fffffff : (int32_t)x2;
                int32_t cy2 = y2 > 0x3fffffff ? 0x3fffffff : (int32_t)y2;
                if (!s->has_buf_damage) {
                    s->buf_dmg_x1 = x; s->buf_dmg_y1 = y; s->buf_dmg_x2 = cx2; s->buf_dmg_y2 = cy2;
                    s->has_buf_damage = 1;
                } else {
                    if (x < s->buf_dmg_x1) s->buf_dmg_x1 = x;
                    if (y < s->buf_dmg_y1) s->buf_dmg_y1 = y;
                    if (cx2 > s->buf_dmg_x2) s->buf_dmg_x2 = cx2;
                    if (cy2 > s->buf_dmg_y2) s->buf_dmg_y2 = cy2;
                }
            }
        } else if (opcode == 3) { // frame(new_id callback)
            uint32_t cb;
            if (rd_u32(&r, &cb) == 0) {
                obj_add(c, cb, OBJ_CALLBACK, 1, NULL);
                if (s->pending_frame_cb) send_callback_done(c, s->pending_frame_cb, now_ms());
                s->pending_frame_cb = cb;
            }
        } else if (opcode == 6) { // commit
            surface_commit(c, s);
        } else if (opcode == 8) { // set_buffer_scale
            int32_t sc;
            if (rd_i32(&r, &sc) == 0 && sc >= 1) s->buffer_scale = sc;
        }
        break;
    }

    case OBJ_XDG_WM_BASE:
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // create_positioner
            uint32_t pid;
            if (rd_u32(&r, &pid) == 0 && !obj_find(c, pid)) {
                WlPositioner *pos = calloc(1, sizeof(*pos));
                if (pos && !obj_add(c, pid, OBJ_XDG_POSITIONER, o->version, pos)) free(pos);
            }
        } else if (opcode == 2) { // get_xdg_surface(new_id, surface)
            uint32_t xid, sid;
            if (rd_u32(&r, &xid) == 0 && rd_u32(&r, &sid) == 0) {
                WlObject *xo = obj_add(c, xid, OBJ_XDG_SURFACE, o->version, NULL);
                if (xo) xo->aux_id = sid;
                WlObject *so = obj_find(c, sid);
                if (so && so->kind == OBJ_SURFACE && so->data) {
                    WlSurface *s = so->data;
                    s->is_xdg = 1;
                    s->xdg_surface_id = xid;
                    s->xdg_configured = 0;
                }
            }
        }
        break;

    case OBJ_XDG_POSITIONER: {
        WlPositioner *pos = o->data;
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // set_size
            rd_i32(&r, &pos->size.width);
            rd_i32(&r, &pos->size.height);
        } else if (opcode == 2) { // set_anchor_rect
            rd_i32(&r, &pos->anchor_rect.x);
            rd_i32(&r, &pos->anchor_rect.y);
            rd_i32(&r, &pos->anchor_rect.width);
            rd_i32(&r, &pos->anchor_rect.height);
        } else if (opcode == 3) { // set_anchor
            rd_u32(&r, &pos->anchor);
        } else if (opcode == 4) { // set_gravity
            rd_u32(&r, &pos->gravity);
        } else if (opcode == 6) { // set_offset
            rd_i32(&r, &pos->size.x);
            rd_i32(&r, &pos->size.y);
        }
        break;
    }

    case OBJ_XDG_SURFACE: {
        uint32_t sid = o->aux_id;
        WlObject *so = obj_find(c, sid);
        WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (opcode == 0) { // destroy
            if (s) s->xdg_surface_id = 0;
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_toplevel(new_id)
            uint32_t tid;
            if (rd_u32(&r, &tid) == 0) {
                WlObject *to = obj_add(c, tid, OBJ_XDG_TOPLEVEL, o->version, NULL);
                if (to) to->aux_id = sid;
                if (s) {
                    s->xdg_toplevel_id = tid;
                    s->size_limits = s->pending_size_limits = (HostWindowSizeLimits){0};
                    s->geometry = s->pending_geometry = (WlRect){0};
                    s->resize_serial = s->pending_ack = 0;
                    s->resizing = 0;
                    s->maximized = s->activated = s->minimized = s->minimize_on_map = 0;
                    s->title_set = 0;
                    s->wine_app = 0;
                    s->app_id[0] = '\0';
                }
            }
        } else if (opcode == 2) { // get_popup(new_id, parent, positioner)
            uint32_t pid, parent, pos;
            if (s && rd_u32(&r, &pid) == 0 && rd_u32(&r, &parent) == 0 && rd_u32(&r, &pos) == 0) {
                WlObject *parent_xdg = obj_find(c, parent);
                WlObject *positioner = obj_find(c, pos);
                if (!parent_xdg || parent_xdg->kind != OBJ_XDG_SURFACE || parent == obj_id ||
                    !positioner || positioner->kind != OBJ_XDG_POSITIONER ||
                    !position_popup(positioner->data, &s->popup_rect)) break;
                WlObject *po = obj_add(c, pid, OBJ_XDG_POPUP, o->version, NULL);
                if (po) {
                    po->aux_id = sid;
                    s->xdg_popup_id = pid;
                    s->popup_parent_id = parent_xdg->aux_id;
                    s->is_popup = 1;
                }
            }
        } else if (opcode == 3) { // set_window_geometry(x, y, w, h)
            int32_t gx, gy, gw, gh;
            if (rd_i32(&r, &gx) == 0 && rd_i32(&r, &gy) == 0 &&
                rd_i32(&r, &gw) == 0 && rd_i32(&r, &gh) == 0 && s) {
                if (gx > 0 || gy > 0) s->is_csd = 1;
                if (gw > 0 && gh > 0) s->pending_geometry = (WlRect){gx, gy, gw, gh};
            }
        } else if (opcode == 4 && s) { // ack_configure(serial)
            rd_u32(&r, &s->pending_ack);
        }
        break;
    }

    case OBJ_XDG_TOPLEVEL: {
        uint32_t sid = o->aux_id;
        WlObject *so = obj_find(c, sid);
        WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (opcode == 0) { // destroy
            if (s) {
                s->xdg_toplevel_id = 0;
                s->toplevel_parent_id = 0;
                surface_hide_window(c, s);
            }
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // set_parent(object parent)
            uint32_t parent_tl = 0;
            if (rd_u32(&r, &parent_tl) == 0 && s) {
                WlObject *po = parent_tl ? obj_find(c, parent_tl) : NULL;
                s->toplevel_parent_id = (po && po->kind == OBJ_XDG_TOPLEVEL) ? po->aux_id : 0;
            }
        } else if (opcode == 2) { // set_title(string)
            char title[256];
            if (rd_str(&r, title, sizeof(title)) == 0 && s) {
                snprintf(s->title, sizeof(s->title), "%s", title);
                s->title_set = 1;
                if (s->has_window && c->comp->hal.win_set_title)
                    c->comp->hal.win_set_title(c->comp->hal.ctx, s->win_id, s->title);
            }
        } else if (opcode == 3) { // set_app_id(string)
            if (s && rd_str(&r, s->app_id, sizeof(s->app_id)) == 0) {
                size_t length = strlen(s->app_id);
                // Wine's Wayland driver uses the executable name and paints Win32 chrome.
                s->wine_app = length > 4 && strcasecmp(s->app_id + length - 4, ".exe") == 0;
                if (s->wine_app) s->is_csd = 1;
            }
        } else if (opcode == 5) { // move(seat, serial)
            if (s && s->has_window && c->comp->hal.win_begin_move)
                c->comp->hal.win_begin_move(c->comp->hal.ctx, s->win_id);
        } else if (opcode == 6) { // resize(seat, serial, edges)
            uint32_t seat_id, serial, edges;
            if (!rd_u32(&r, &seat_id) && !rd_u32(&r, &serial) && !rd_u32(&r, &edges)) {
                WlObject *seat = obj_find(c, seat_id);
                if (s && s->has_window && !s->resizing && seat && seat->kind == OBJ_SEAT &&
                    s->win_id == c->resize_press_window && serial == c->resize_press_serial &&
                    edges > 0 && edges <= DISPLAY_EDGE_BOTTOM_RIGHT && (edges & 3u) != 3u &&
                    c->comp->hal.win_begin_resize) {
                    c->resize_press_window = 0;
                    c->comp->hal.win_begin_resize(c->comp->hal.ctx, s->win_id, edges);
                }
            }
        } else if ((opcode == 7 || opcode == 8) && s) { // set_max_size / set_min_size
            int32_t width, height;
            if (!rd_i32(&r, &width) && !rd_i32(&r, &height)) {
                if (width < 0 || height < 0) {
                    invalid_window_size_limits(c, s);
                } else if (opcode == 7) {
                    s->pending_size_limits.max_width = width;
                    s->pending_size_limits.max_height = height;
                } else {
                    s->pending_size_limits.min_width = width;
                    s->pending_size_limits.min_height = height;
                }
            }
        } else if ((opcode == 9 || opcode == 10) && s && c->comp->hal.win_set_maximized) {
            int maximized = opcode == 9;
            if (s->has_window) {
                c->comp->hal.win_set_maximized(c->comp->hal.ctx, s->win_id, maximized);
            } else {
                s->maximized = maximized;
                if (s->xdg_configured) configure_toplevel(c, s, 0, 0);
            }
        } else if ((opcode == 11 || opcode == 12) && s) { // set_fullscreen(output) / unset_fullscreen
            int fullscreen = opcode == 11;
            if (s->fullscreen != fullscreen) {
                s->fullscreen = fullscreen;
                if (s->has_window && c->comp->hal.win_set_fullscreen)
                    c->comp->hal.win_set_fullscreen(c->comp->hal.ctx, s->win_id, fullscreen);
                if (s->xdg_configured && !s->minimized) configure_toplevel(c, s, 0, 0);
            }
        } else if (opcode == 13 && s && c->comp->hal.win_minimize) {
            if (s->has_window) {
                s->minimized = 1;
                c->comp->hal.win_minimize(c->comp->hal.ctx, s->win_id);
            } else {
                s->minimize_on_map = 1;
            }
        }
        break;
    }

    case OBJ_XDG_POPUP: {
        uint32_t sid = o->aux_id;
        WlObject *so = obj_find(c, sid);
        WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (opcode == 0) {
            if (s) {
                s->xdg_popup_id = 0;
                s->popup_parent_id = 0;
                s->is_popup = 0;
                if (s->has_window && c->comp->hal.win_destroy) {
                    c->comp->hal.win_destroy(c->comp->hal.ctx, s->win_id);
                    s->has_window = 0;
                }
            }
            obj_remove(c, obj_id, 1);
        }
        break;
    }

    case OBJ_SEAT:
        if (opcode == 0) { // get_pointer
            uint32_t pid;
            if (rd_u32(&r, &pid) == 0) {
                obj_add(c, pid, OBJ_POINTER, o->version, NULL);
                if (c->pointer_count < 8) c->pointer_ids[c->pointer_count++] = pid;
            }
        } else if (opcode == 1) { // get_keyboard
            uint32_t kid;
            if (rd_u32(&r, &kid) == 0) {
                obj_add(c, kid, OBJ_KEYBOARD, o->version, NULL);
                if (c->keyboard_count < 8) c->keyboard_ids[c->keyboard_count++] = kid;
                if (c->comp->keymap_fd >= 0) {
                    WlMsg m;
                    msg_begin(&m, kid, 0); // wl_keyboard.keymap
                    msg_u32(&m, 1u);       // WL_KEYBOARD_KEYMAP_FORMAT_XKB_V1
                    msg_u32(&m, c->comp->keymap_size);
                    client_send_with_fd(c, &m, c->comp->keymap_fd);
                }
                if (o->version >= 4) {
                    WlMsg m;
                    msg_begin(&m, kid, 5); // wl_keyboard.repeat_info
                    msg_i32(&m, 25);
                    msg_i32(&m, 600);
                    client_send(c, &m);
                }
            }
        } else if (opcode == 2) { // get_touch
            uint32_t tid;
            if (rd_u32(&r, &tid) == 0) obj_add(c, tid, OBJ_TOUCH, o->version, NULL);
        } else if (opcode == 3) { // release
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_POINTER:
        if (opcode == 0) { // set_cursor(serial, surface, hx, hy)
            uint32_t serial, sid;
            int32_t hx, hy;
            if (rd_u32(&r, &serial) == 0 && rd_u32(&r, &sid) == 0 &&
                rd_i32(&r, &hx) == 0 && rd_i32(&r, &hy) == 0) {
                WlSurface *cursor = surface_find(c, sid);
                if (cursor) cursor->is_cursor = 1;
                set_cursor_shape(c, sid ? 1 : 0); // the host shows its own for the client's picture
            }
        } else if (opcode == 1) { // release
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_KEYBOARD:
    case OBJ_TOUCH:
    case OBJ_OUTPUT:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_POINTER_CONSTRAINTS:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        else if (opcode == 1 || opcode == 2) {
            uint32_t id, surface, pointer, region, lifetime;
            if (rd_u32(&r, &id) || rd_u32(&r, &surface) || rd_u32(&r, &pointer) ||
                rd_u32(&r, &region) || rd_u32(&r, &lifetime)) break;
            WlObject *s = obj_find(c, surface), *p = obj_find(c, pointer);
            WlObject *area = region ? obj_find(c, region) : NULL;
            if (!s || s->kind != OBJ_SURFACE || !p || p->kind != OBJ_POINTER ||
                (region && (!area || area->kind != OBJ_REGION)) ||
                (lifetime != 1 && lifetime != 2) || obj_find(c, id)) break;
            for (size_t i = 0; i < c->object_count; ++i) {
                WlObject *constraint = &c->objects[i];
                if (constraint->kind != OBJ_POINTER_CONSTRAINT || constraint->aux_id != surface) continue;
                WlMsg error;
                msg_begin(&error, 1, 0); // wl_display.error
                msg_u32(&error, obj_id);
                msg_u32(&error, 1); // already_constrained (one seat)
                msg_str(&error, "Surface already has a pointer constraint");
                client_send(c, &error);
                return;
            }
            WlConstraint *data = calloc(1, sizeof(*data));
            WlObject *constraint = data ? obj_add(c, id, OBJ_POINTER_CONSTRAINT, 1, data) : NULL;
            if (!constraint) {
                free(data);
                break;
            }
            constraint->aux_id = surface;
            data->confine = opcode == 2;
            data->oneshot = lifetime == 1;
            // zwp_locked_pointer_v1.locked is for when the host has done it (EV_POINTER_LOCKED).
            if (!data->confine) report_pointer_lock(c, s->data, 1);
        }
        break;

    case OBJ_RELATIVE_POINTER_MGR:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        else if (opcode == 1) {
            uint32_t id, pointer;
            if (!rd_u32(&r, &id) && !rd_u32(&r, &pointer)) {
                WlObject *p = obj_find(c, pointer);
                if (p && p->kind == OBJ_POINTER && !obj_find(c, id)) {
                    WlObject *relative = obj_add(c, id, OBJ_RELATIVE_POINTER, 1, NULL);
                    if (relative) relative->aux_id = pointer;
                }
            }
        }
        break;

    case OBJ_POINTER_CONSTRAINT:
        if (opcode == 0) {
            const WlConstraint *constraint = o->data;
            if (constraint && !constraint->confine) report_pointer_lock(c, surface_find(c, o->aux_id), 0);
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_RELATIVE_POINTER:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_CURSOR_SHAPE_MGR:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        else if (opcode == 1) { // get_pointer(new_id, pointer)
            uint32_t id, pointer;
            if (!rd_u32(&r, &id) && !rd_u32(&r, &pointer)) {
                WlObject *p = obj_find(c, pointer);
                if (p && p->kind == OBJ_POINTER && !obj_find(c, id)) {
                    WlObject *dev = obj_add(c, id, OBJ_CURSOR_SHAPE_DEV, 1, NULL);
                    if (dev) dev->aux_id = pointer;
                }
            }
        }
        break;

    case OBJ_CURSOR_SHAPE_DEV:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        else if (opcode == 1) { // set_shape(serial, shape)
            uint32_t serial, shape;
            if (!rd_u32(&r, &serial) && !rd_u32(&r, &shape)) set_cursor_shape(c, shape);
        }
        break;

    case OBJ_POINTER_GESTURES:
        if (opcode == 0) { // get_swipe_gesture(id, pointer)
            uint32_t id, pointer;
            if (!rd_u32(&r, &id) && !rd_u32(&r, &pointer) && !obj_find(c, id)) {
                WlObject *g = obj_add(c, id, OBJ_SWIPE_GESTURE, 1, NULL);
                if (g) g->aux_id = pointer;
            }
        } else if (opcode == 1) { // get_pinch_gesture(id, pointer)
            uint32_t id, pointer;
            if (!rd_u32(&r, &id) && !rd_u32(&r, &pointer) && !obj_find(c, id)) {
                WlObject *g = obj_add(c, id, OBJ_PINCH_GESTURE, 1, NULL);
                if (g) g->aux_id = pointer;
            }
        } else if (opcode == 2) { // release
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_PINCH_GESTURE:
    case OBJ_SWIPE_GESTURE:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_LAYER_SHELL:
        if (opcode == 0) { // get_layer_surface(id, surface, output, layer, namespace)
            uint32_t lid, sid, out_id, layer;
            char ns[128] = {0};
            if (!rd_u32(&r, &lid) && !rd_u32(&r, &sid) && !rd_u32(&r, &out_id) &&
                !rd_u32(&r, &layer) && !rd_str(&r, ns, sizeof(ns)) && !obj_find(c, lid)) {
                WlObject *lo = obj_add(c, lid, OBJ_LAYER_SURFACE, o->version, NULL);
                if (lo) lo->aux_id = sid;
                WlObject *so = obj_find(c, sid);
                WlSurface *surf = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
                if (surf) {
                    surf->layer_surface_id = lid;
                    surf->is_csd = 1;
                    if (ns[0]) snprintf(surf->title, sizeof(surf->title), "%s", ns);
                }
            }
        } else if (opcode == 1) { // destroy
            obj_remove(c, obj_id, 1);
        }
        break;


    case OBJ_LAYER_SURFACE: {
        WlObject *so = o->aux_id ? obj_find(c, o->aux_id) : NULL;
        WlSurface *surf = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (opcode == 0 && surf) { // set_size(width, height)
            uint32_t w = 0, h = 0;
            if (!rd_u32(&r, &w) && !rd_u32(&r, &h)) {
                surf->layer_w = w;
                surf->layer_h = h;
            }
        } else if (opcode == 6 && surf) { // ack_configure(serial)
            uint32_t serial = 0;
            if (!rd_u32(&r, &serial)) surf->layer_configured = 1;
        } else if (opcode == 7) { // destroy
            if (surf) {
                surface_hide_window(c, surf);
                surf->layer_surface_id = 0;
                surf->layer_configured = 0;
            }
            obj_remove(c, obj_id, 1);
        }
        break;
    }

    case OBJ_SUBCOMPOSITOR:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_subsurface(new_id, surface, parent)
            uint32_t sub_id, sid, pid;
            if (rd_u32(&r, &sub_id) == 0 && rd_u32(&r, &sid) == 0 && rd_u32(&r, &pid) == 0) {
                WlObject *subo = obj_add(c, sub_id, OBJ_SUBSURFACE, 1, NULL);
                if (subo) subo->aux_id = sid;
                WlObject *so = obj_find(c, sid);
                if (so && so->kind == OBJ_SURFACE && so->data) {
                    WlSurface *ss = so->data;
                    ss->is_subsurface = 1;
                    ss->parent_surface_id = pid;
                }
            }
        }
        break;

    case OBJ_SUBSURFACE: {
        WlSurface *child = surface_find(c, o->aux_id);
        if (opcode == 0) {
            if (child) {
                surface_hide_window(c, child);
                child->is_subsurface = 0;
                child->sub_desync = 0;
                child->parent_surface_id = 0;
            }
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1 && child) { // set_position(x, y)
            int32_t x, y;
            if (!rd_i32(&r, &x) && !rd_i32(&r, &y)) {
                child->sub_pending_x = x;
                child->sub_pending_y = y;
            }
        } else if ((opcode == 4 || opcode == 5) && child) { // set_sync / set_desync
            child->sub_desync = opcode == 5;
        }
        break;
    }

    case OBJ_DECORATION_MGR:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_toplevel_decoration(new_id, toplevel)
            uint32_t did, tid;
            if (rd_u32(&r, &did) == 0 && rd_u32(&r, &tid) == 0) {
                WlObject *dobj = obj_add(c, did, OBJ_DECORATION, 1, NULL);
                WlObject *to = obj_find(c, tid);
                if (dobj && to) dobj->aux_id = to->aux_id; // surface id
            }
        }
        break;

    case OBJ_DECORATION: {
        WlObject *so = obj_find(c, o->aux_id);
        WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // set_mode(uint mode): 1=CLIENT_SIDE, 2=SERVER_SIDE
            uint32_t mode = 1;
            (void)rd_u32(&r, &mode);
            if (mode != 1u && mode != 2u) mode = 1u;
            if (s) s->is_csd = (mode == 1u) ? 1 : 0;
            WlMsg m;
            msg_begin(&m, obj_id, 0);
            msg_u32(&m, mode);
            client_send(c, &m);
        } else if (opcode == 2) { // unset_mode
            if (s) s->is_csd = 1;
            WlMsg m;
            msg_begin(&m, obj_id, 0);
            msg_u32(&m, 1u); // default to CLIENT_SIDE if client supports CSD
            client_send(c, &m);
        }
        break;
    }

    case OBJ_FRACTIONAL_SCALE_MGR:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_fractional_scale(new_id, surface)
            uint32_t fsid, sid;
            if (rd_u32(&r, &fsid) == 0 && rd_u32(&r, &sid) == 0) {
                WlObject *fo = obj_add(c, fsid, OBJ_FRACTIONAL_SCALE, 1, NULL);
                if (fo) fo->aux_id = sid;
                int32_t scale = c->comp->hal.get_scale ? c->comp->hal.get_scale(c->comp->hal.ctx) : 1;
                if (scale < 1) scale = 1;
                WlMsg m;
                msg_begin(&m, fsid, 0); // preferred_scale(scale * 120)
                msg_u32(&m, (uint32_t)(scale * 120));
                client_send(c, &m);
            }
        }
        break;

    case OBJ_FRACTIONAL_SCALE:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_VIEWPORTER:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_viewport(new_id, surface)
            uint32_t vid, sid;
            if (rd_u32(&r, &vid) == 0 && rd_u32(&r, &sid) == 0) {
                WlObject *vo = obj_add(c, vid, OBJ_VIEWPORT, 1, NULL);
                if (vo) vo->aux_id = sid;
            }
        }
        break;

    case OBJ_VIEWPORT: {
        WlObject *so = obj_find(c, o->aux_id);
        WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (opcode == 0) {
            if (s) {
                s->vp_source = (WlRect){0};
                s->vp_dst_w = 0;
                s->vp_dst_h = 0;
            }
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1 && s) { // set_source(fixed x, fixed y, fixed width, fixed height)
            WlRect source;
            if (rd_i32(&r, &source.x) || rd_i32(&r, &source.y) ||
                rd_i32(&r, &source.width) || rd_i32(&r, &source.height)) break;
            if (source.x == -256 && source.y == -256 && source.width == -256 && source.height == -256)
                s->vp_source = (WlRect){0};
            else if (source.x >= 0 && source.y >= 0 && source.width > 0 && source.height > 0)
                s->vp_source = source;
        } else if (opcode == 2) { // set_destination(int width, int height)
            int32_t dw, dh;
            if (rd_i32(&r, &dw) == 0 && rd_i32(&r, &dh) == 0 && s) {
                s->vp_dst_w = dw > 0 ? dw : 0;
                s->vp_dst_h = dh > 0 ? dh : 0;
            }
        }
        break;
    }

    case OBJ_TEXT_INPUT_MGR_V3:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_text_input(new_id, seat)
            uint32_t tid, seat_id;
            if (rd_u32(&r, &tid) == 0 && rd_u32(&r, &seat_id) == 0) {
                WlTextInput *ti = calloc(1, sizeof(*ti));
                if (ti && !obj_add(c, tid, OBJ_TEXT_INPUT_V3, 1, ti)) {
                    free(ti); // id 0, or the table is full
                    ti = NULL;
                }
                if (ti) {
                    ti->obj_id = tid;
                    if (c->text_input_count < 8) c->text_input_ids[c->text_input_count++] = tid;
                    if (c->keyboard_focus_surface) {
                        WlMsg en;
                        msg_begin(&en, tid, 0); // zwp_text_input_v3.enter
                        msg_u32(&en, c->keyboard_focus_surface);
                        client_send(c, &en);
                    }
                }
            }
        }
        break;

    case OBJ_TEXT_INPUT_V3: {
        WlTextInput *ti = o->data;
        if (!ti) break;
        WlTextState *pending = &ti->pending;
        if (opcode == 0) { // destroy
            int enabled = ti->now.enabled;
            obj_remove(c, obj_id, 1);
            if (enabled) report_text_input(c, surface_find(c, c->keyboard_focus_surface));
        } else if (opcode == 7) { // commit
            text_input_commit(c, ti);
        } else if (!c->keyboard_focus_surface) {
            // What was said of a field after the keyboard left it.
        } else if (opcode == 1) { // enable
            *pending = (WlTextState){.enabled = 1};
        } else if (opcode == 2) { // disable
            pending->enabled = 0;
        } else if (opcode == 5) { // set_content_type(hint, purpose)
            uint32_t hint, purpose;
            if (!rd_u32(&r, &hint) && !rd_u32(&r, &purpose)) pending->hint = hint, pending->purpose = purpose;
        } else if (opcode == 6) { // set_cursor_rectangle(x, y, w, h)
            WlRect caret;
            if (!rd_i32(&r, &caret.x) && !rd_i32(&r, &caret.y) && !rd_i32(&r, &caret.width) && !rd_i32(&r, &caret.height))
                pending->caret = caret, pending->has_caret = 1;
        }
        break;
    }

    case OBJ_DATA_MGR:
        if (opcode == 0) { // create_data_source
            uint32_t did;
            if (rd_u32(&r, &did) == 0) {
                WlDataSource *ds = calloc(1, sizeof(*ds));
                if (ds) {
                    ds->obj_id = did;
                    if (!obj_add(c, did, OBJ_DATA_SOURCE, o->version, ds)) free(ds);
                }
            }
        } else if (opcode == 1) { // get_data_device(new_id, seat)
            uint32_t did, seat;
            if (rd_u32(&r, &did) == 0 && rd_u32(&r, &seat) == 0) {
                obj_add(c, did, OBJ_DATA_DEVICE, o->version, NULL);
                if (c->data_device_count < 8) c->data_device_ids[c->data_device_count++] = did;
                if (c->keyboard_focus_surface) offer_selection(c, SELECTION_CLIPBOARD, did);
            }
        }
        break;

    case OBJ_DATA_DEVICE:
        if (opcode == 1) { // set_selection(object source, uint serial)
            uint32_t source, serial;
            if (!rd_u32(&r, &source) && !rd_u32(&r, &serial)) client_sets_selection(c, SELECTION_CLIPBOARD, source);
        } else if (opcode == 2) { // release
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_DATA_SOURCE:
    case OBJ_PRIMARY_SELECTION_SOURCE:
        if (opcode == 0) { // offer(string mime_type)
            char mime[256];
            if (rd_str(&r, mime, sizeof(mime)) == 0) source_offer(o->data, mime);
        } else if (opcode == 1) { // destroy
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_DATA_OFFER:
        if (opcode == 0) { // accept(uint serial, string mime_type)
            uint32_t serial = 0;
            char mime[128];
            (void)rd_u32(&r, &serial);
            (void)rd_str(&r, mime, sizeof(mime));
        } else if (opcode == 1) { // receive(string mime_type, fd)
            char mime[256] = "";
            int64_t fd = client_pop_fd(c);
            (void)rd_str(&r, mime, sizeof(mime));
            if (fd < 0) break;
            const char *files = o->data;
            if (files) start_paste(c->comp, fd, strdup(files), strlen(files));
            else receive_selection(c, o, SELECTION_CLIPBOARD, mime, fd);
        } else if (opcode == 2) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 3) { // finish
            // Client completed reading DnD payload.
        } else if (opcode == 4) { // set_actions(uint dnd_actions, uint preferred_action)
            uint32_t actions = 0, preferred = 0;
            if (rd_u32(&r, &actions) == 0 && rd_u32(&r, &preferred) == 0 && o->version >= 3) {
                uint32_t chosen = (actions & 1u) ? 1u : (preferred ? preferred : 0u);
                WlMsg act;
                msg_begin(&act, obj_id, 2); // wl_data_offer.action
                msg_u32(&act, chosen);
                client_send(c, &act);
            }
        }
        break;

    case OBJ_PRIMARY_SELECTION_MGR:
        if (opcode == 0) { // create_source(new_id)
            uint32_t sid = 0;
            if (rd_u32(&r, &sid) == 0) {
                WlDataSource *ds = calloc(1, sizeof(*ds));
                if (ds) {
                    ds->obj_id = sid;
                    if (!obj_add(c, sid, OBJ_PRIMARY_SELECTION_SOURCE, 1, ds)) free(ds);
                }
            }
        } else if (opcode == 1) { // get_device(new_id, seat)
            uint32_t did = 0, seat = 0;
            if (rd_u32(&r, &did) == 0 && rd_u32(&r, &seat) == 0) {
                obj_add(c, did, OBJ_PRIMARY_SELECTION_DEVICE, 1, NULL);
                if (c->primary_device_count < 8) c->primary_device_ids[c->primary_device_count++] = did;
                if (c->keyboard_focus_surface) offer_selection(c, SELECTION_PRIMARY, did);
            }
        } else if (opcode == 2) { // destroy
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_PRIMARY_SELECTION_DEVICE:
        if (opcode == 0) { // set_selection(object source, uint serial)
            uint32_t source, serial;
            if (!rd_u32(&r, &source) && !rd_u32(&r, &serial)) client_sets_selection(c, SELECTION_PRIMARY, source);
        } else if (opcode == 1) { // destroy
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_PRIMARY_SELECTION_OFFER:
        if (opcode == 0) { // receive(string mime_type, fd)
            char mime[256] = "";
            int64_t fd = client_pop_fd(c);
            (void)rd_str(&r, mime, sizeof(mime));
            if (fd >= 0) receive_selection(c, o, SELECTION_PRIMARY, mime, fd);
        } else if (opcode == 1) { // destroy
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_XDG_ACTIVATION:
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_activation_token(new_id)
            uint32_t tid = 0;
            if (rd_u32(&r, &tid) == 0)
                obj_add(c, tid, OBJ_XDG_ACTIVATION_TOKEN, 1, NULL);
        } else if (opcode == 2) { // activate(string token, object surface)
            char token[128];
            uint32_t sid = 0;
            if (rd_str(&r, token, sizeof(token)) == 0 && rd_u32(&r, &sid) == 0) {
                WlObject *so = obj_find(c, sid);
                WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
                if (s) activate(c, s, 1);
            }
        }
        break;

    case OBJ_XDG_ACTIVATION_TOKEN:
        if (opcode == 3) { // commit()
            char tok[48];
            snprintf(tok, sizeof(tok), "vmia-act-%u", ++c->comp->next_serial);
            WlMsg dm;
            msg_begin(&dm, obj_id, 0); // xdg_activation_token_v1.done(token)
            msg_str(&dm, tok);
            client_send(c, &dm);
        } else if (opcode == 4) { // destroy
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_TOPLEVEL_ICON_MGR:
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // create_icon(new_id)
            uint32_t iid = 0;
            if (rd_u32(&r, &iid) == 0)
                obj_add(c, iid, OBJ_TOPLEVEL_ICON, 1, NULL);
        }
        break;

    case OBJ_TOPLEVEL_ICON:
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_IDLE_INHIBIT_MGR:
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // create_inhibitor(new_id, surface)
            uint32_t iid = 0, sid = 0;
            if (rd_u32(&r, &iid) == 0 && rd_u32(&r, &sid) == 0) {
                if (obj_add(c, iid, OBJ_IDLE_INHIBITOR, 1, NULL)) {
                    c->comp->idle_inhibitors++;
                    if (c->comp->idle_inhibitors == 1 && c->comp->hal.set_idle_inhibit)
                        c->comp->hal.set_idle_inhibit(c->comp->hal.ctx, 1);
                }
            }
        }
        break;

    case OBJ_IDLE_INHIBITOR:
        if (opcode == 0) { // destroy
            obj_remove(c, obj_id, 1);
        }
        break;

    default:
        break;
    }
}

// ============================================================================
// Client Socket I/O
// ============================================================================

// Reads what the client sent, once, and handles each whole request in it. 1 when it read something.
static int client_read(WlClient *c) {
    if (c->in_len >= sizeof(c->in_buf)) { c->dead = 1; return 0; }
    const WaylandIo *io = &c->comp->io;
    int64_t files[16];
    size_t file_count = 0;
    int64_t n = io->receive(io->ctx, c->conn, c->in_buf + c->in_len, sizeof(c->in_buf) - c->in_len, files, 16,
                            &file_count);
    for (size_t i = 0; i < file_count; ++i) {
        if (c->in_fd_count < WL_FD_QUEUE) {
            size_t tail = (c->in_fd_head + c->in_fd_count) % WL_FD_QUEUE;
            c->in_fds[tail] = files[i];
            c->in_fd_count++;
        } else {
            io->close(io->ctx, files[i]);
        }
    }
    if (n <= 0) {
        if (n != WAYLAND_IO_AGAIN) c->dead = 1;
        return 0;
    }
    c->in_len += (size_t)n;

    size_t off = 0;
    while (off + 8 <= c->in_len && !c->dead) {
        uint32_t obj_id, word1;
        memcpy(&obj_id, c->in_buf + off, 4);
        memcpy(&word1, c->in_buf + off + 4, 4);
        uint16_t opcode = (uint16_t)(word1 & 0xffffu);
        uint16_t size = (uint16_t)(word1 >> 16);
        if (size < 8 || (size & 3u)) { c->dead = 1; break; }
        if (off + size > c->in_len) break;
        handle_request(c, obj_id, opcode, c->in_buf + off + 8, (size_t)size - 8);
        off += size;
    }
    if (off > 0) {
        if (off < c->in_len) memmove(c->in_buf, c->in_buf + off, c->in_len - off);
        c->in_len -= off;
    }
    client_flush(c);
    return 1;
}

static void client_destroy(WlClient *c) {
    if (!c) return;
    c->dead = 1; // it is told of nothing that its end changes
    const WaylandIo *io = &c->comp->io;
    while (c->in_fd_count > 0) io->close(io->ctx, client_pop_fd(c));
    for (size_t i = 0; i < c->object_count; ++i) obj_destroy_data(c, &c->objects[i]);
    if (c->conn >= 0) io->close(io->ctx, c->conn);
    free(c);
}

// ============================================================================
// Host Event Dispatch -> Wayland Input / Configure / Close
// ============================================================================

static WlSurface *find_surface_by_win(WaylandCompositor *comp, uint32_t win_id, WlClient **out_client) {
    for (size_t ci = 0; ci < WL_MAX_CLIENTS; ++ci) {
        WlClient *c = comp->clients[ci];
        if (!c || c->dead) continue;
        for (size_t oi = 0; oi < c->object_count; ++oi) {
            if (c->objects[oi].kind == OBJ_SURFACE && c->objects[oi].data) {
                WlSurface *s = c->objects[oi].data;
                if (s->has_window && s->win_id == win_id) {
                    *out_client = c;
                    return s;
                }
            }
        }
    }
    return NULL;
}

static void send_pointer_frame(WlClient *c, uint32_t pid) {
    WlObject *po = obj_find(c, pid);
    if (po && po->version >= 5) {
        WlMsg m;
        msg_begin(&m, pid, 5); // wl_pointer.frame
        client_send(c, &m);
    }
}

// Whether the press or release is news to the client: a held key's repeated press is not.
static int key_changes(WaylandCompositor *comp, uint32_t key, int pressed) {
    if (key >= 32 * sizeof comp->keys_down / sizeof comp->keys_down[0]) return 1;
    uint32_t *word = &comp->keys_down[key / 32];
    const uint32_t bit = 1u << (key % 32);
    if (!pressed) {
        *word &= ~bit;
        return 1; // held since before a snapshot, perhaps, whose restore knows of no key
    }
    if (*word & bit) return 0;
    *word |= bit;
    return 1;
}

// The keyboard leaves the client, and its text inputs with it.
static void keyboard_leave(WlClient *c) {
    const uint32_t from = c->keyboard_focus_surface;
    WlSurface *s = surface_find(c, from);
    const int typed = enabled_text_input(c) != NULL;
    WlMsg m;
    for (size_t i = 0; i < c->keyboard_count; ++i) {
        msg_begin(&m, c->keyboard_ids[i], 2); // wl_keyboard.leave
        msg_u32(&m, ++c->comp->next_serial);
        msg_u32(&m, from);
        client_send(c, &m);
    }
    for (size_t i = 0; i < c->text_input_count; ++i) {
        msg_begin(&m, c->text_input_ids[i], 1); // zwp_text_input_v3.leave
        msg_u32(&m, from);
        client_send(c, &m);
    }
    c->keyboard_focus_surface = 0;
    forget_text(c);
    if (typed) report_text_input(c, s);
    if (s) activate(c, s, 0);
    client_flush(c);
}

// The keyboard is `s`'s: of one surface at a time, whoever's it was.
static void keyboard_enter(WlClient *c, WlSurface *s) {
    WaylandCompositor *comp = c->comp;
    if (c->keyboard_focus_surface != s->obj_id) {
        WlClient *before = keyboard_client(comp);
        if (before) keyboard_leave(before);
        // A client knows what it can paste before it has a key to paste with.
        for (int which = 0; before != c && which < SELECTIONS; ++which) offer_to(c, which);
        uint32_t held[32 * sizeof comp->keys_down / sizeof comp->keys_down[0]];
        size_t count = 0;
        for (uint32_t key = 0; key < sizeof held / sizeof held[0]; ++key)
            if (comp->keys_down[key / 32] >> (key % 32) & 1) held[count++] = key;
        WlMsg m;
        for (size_t i = 0; i < c->keyboard_count; ++i) {
            msg_begin(&m, c->keyboard_ids[i], 1); // wl_keyboard.enter
            msg_u32(&m, ++comp->next_serial);
            msg_u32(&m, s->obj_id);
            msg_array(&m, held, count * sizeof held[0]);
            client_send(c, &m);
        }
        for (size_t i = 0; i < c->text_input_count; ++i) {
            msg_begin(&m, c->text_input_ids[i], 0); // zwp_text_input_v3.enter
            msg_u32(&m, s->obj_id);
            client_send(c, &m);
        }
        c->keyboard_focus_surface = s->obj_id;
    }
    activate(c, s, 1);
}

// The longest beginning of `text` of at most `most` bytes that cuts no character.
static size_t utf8_prefix(const char *text, size_t most) {
    size_t length = strlen(text);
    if (length <= most) return length;
    for (size_t cut = most; cut + 4 > most; --cut) // a character has 4 bytes at most
        if (((unsigned char)text[cut] & 0xc0u) != 0x80u) return cut;
    return most; // it is no UTF-8
}

// What an input method makes, for the text input that takes text: `preedit` is not yet text and `commit` is
// (NULL: none).
static void send_ime_text(WlClient *c, const WlTextInput *ti, const char *preedit, int32_t begin, int32_t end,
                          const char *commit) {
    WlMsg m;
    msg_begin(&m, ti->obj_id, 2); // preedit_string(text, cursor_begin, cursor_end)
    msg_str(&m, preedit);
    msg_i32(&m, begin);
    msg_i32(&m, end);
    client_send(c, &m);
    if (commit) {
        msg_begin(&m, ti->obj_id, 3); // commit_string(text)
        msg_str(&m, commit);
        client_send(c, &m);
    }
    msg_begin(&m, ti->obj_id, 5); // done(serial)
    msg_u32(&m, ti->commit_serial);
    client_send(c, &m);
}

static void dispatch_host_event(WaylandCompositor *comp, const HostEvent *ev) {
    if (ev->kind == EV_CLIPBOARD_CHANGED) {
        clip_read_reset(comp);
        set_selection(comp, SELECTION_CLIPBOARD, NULL, 0, 1);
        return;
    }
    if (ev->kind == EV_SCALE_CHANGED) {
        int32_t scale = ev->u1 >= 1u ? (int32_t)ev->u1 : 1;
        int32_t sw = ev->w, sh = ev->h;
        if (sw <= 0 || sh <= 0) screen_size(comp, &sw, &sh);
        for (size_t ci = 0; ci < WL_MAX_CLIENTS; ++ci) {
            WlClient *cl = comp->clients[ci];
            if (!cl || cl->dead) continue;
            for (size_t oi = 0; oi < cl->output_count; ++oi) {
                uint32_t oid = cl->output_ids[oi];
                WlObject *oo = obj_find(cl, oid);
                uint32_t over = oo ? oo->version : 1;
                WlMsg m;
                msg_begin(&m, oid, 1); // wl_output.mode
                msg_u32(&m, 3u); // CURRENT | PREFERRED
                msg_i32(&m, sw * scale);
                msg_i32(&m, sh * scale);
                msg_i32(&m, 60000);
                client_send(cl, &m);
                if (over >= 2) {
                    msg_begin(&m, oid, 3); // wl_output.scale
                    msg_i32(&m, scale);
                    client_send(cl, &m);
                    msg_begin(&m, oid, 2); // wl_output.done
                    client_send(cl, &m);
                }
            }
            for (size_t i = 0; i < cl->object_count; ++i) {
                if (cl->objects[i].kind == OBJ_FRACTIONAL_SCALE) {
                    WlMsg fs;
                    msg_begin(&fs, cl->objects[i].id, 0); // wp_fractional_scale_v1.preferred_scale
                    msg_u32(&fs, (uint32_t)(scale * 120));
                    client_send(cl, &fs);
                }
            }
            client_flush(cl);
        }
        return;
    }
    WlClient *c = NULL;
    WlSurface *s = find_surface_by_win(comp, ev->win_id, &c);
    if (!s || !c) return;

    switch (ev->kind) {
    case EV_POINTER_MOTION:
        if (c->pointer_focus_surface == s->obj_id) {
            int32_t dx = wl_fixed(ev->x - c->pointer_x), dy = wl_fixed(ev->y - c->pointer_y);
            for (size_t i = 0; (dx || dy) && i < c->object_count; ++i) {
                WlObject *relative = &c->objects[i];
                if (relative->kind != OBJ_RELATIVE_POINTER || !relative->aux_id) continue;
                struct timespec ts;
                clock_gettime(CLOCK_MONOTONIC, &ts);
                uint64_t time = (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
                WlMsg motion;
                msg_begin(&motion, relative->id, 0);
                msg_u32(&motion, (uint32_t)(time >> 32));
                msg_u32(&motion, (uint32_t)time);
                msg_i32(&motion, dx); msg_i32(&motion, dy);
                msg_i32(&motion, dx); msg_i32(&motion, dy);
                client_send(c, &motion);
            }
        }
        c->pointer_x = ev->x;
        c->pointer_y = ev->y;
        for (size_t i = 0; i < c->pointer_count; ++i) {
            uint32_t pid = c->pointer_ids[i];
            if (c->pointer_focus_surface != s->obj_id) {
                if (c->pointer_focus_surface && obj_find(c, c->pointer_focus_surface)) {
                    WlMsg lv;
                    msg_begin(&lv, pid, 1); // leave
                    msg_u32(&lv, ++comp->next_serial);
                    msg_u32(&lv, c->pointer_focus_surface);
                    client_send(c, &lv);
                }
                WlMsg en;
                msg_begin(&en, pid, 0); // enter
                msg_u32(&en, ++comp->next_serial);
                msg_u32(&en, s->obj_id);
                msg_i32(&en, wl_fixed(ev->x));
                msg_i32(&en, wl_fixed(ev->y));
                client_send(c, &en);
            }
            WlMsg mo;
            msg_begin(&mo, pid, 2); // motion
            msg_u32(&mo, ev->time_ms);
            msg_i32(&mo, wl_fixed(ev->x));
            msg_i32(&mo, wl_fixed(ev->y));
            client_send(c, &mo);
            send_pointer_frame(c, pid);
        }
        c->pointer_focus_surface = s->obj_id;
        break;

    case EV_POINTER_LEAVE:
        if (c->pointer_focus_surface == s->obj_id) {
            for (size_t i = 0; i < c->pointer_count; ++i) {
                uint32_t pid = c->pointer_ids[i];
                WlMsg lv;
                msg_begin(&lv, pid, 1);
                msg_u32(&lv, ++comp->next_serial);
                msg_u32(&lv, s->obj_id);
                client_send(c, &lv);
                send_pointer_frame(c, pid);
            }
            c->pointer_focus_surface = 0;
        }
        break;

    case EV_POINTER_BUTTON: {
        uint32_t serial = ++comp->next_serial;
        if (ev->u2 && c->pointer_focus_surface != s->obj_id) {
            for (size_t i = 0; i < c->pointer_count; ++i) {
                uint32_t pid = c->pointer_ids[i];
                if (c->pointer_focus_surface && obj_find(c, c->pointer_focus_surface)) {
                    WlMsg lv;
                    msg_begin(&lv, pid, 1); // wl_pointer.leave
                    msg_u32(&lv, ++comp->next_serial);
                    msg_u32(&lv, c->pointer_focus_surface);
                    client_send(c, &lv);
                }
                WlMsg en;
                msg_begin(&en, pid, 0); // wl_pointer.enter
                msg_u32(&en, ++comp->next_serial);
                msg_u32(&en, s->obj_id);
                msg_i32(&en, wl_fixed(c->pointer_x));
                msg_i32(&en, wl_fixed(c->pointer_y));
                client_send(c, &en);
                send_pointer_frame(c, pid);
            }
            c->pointer_focus_surface = s->obj_id;
            serial = ++comp->next_serial;
        }
        if (ev->u1 == DISPLAY_BTN_LEFT) {
            c->resize_press_window = ev->u2 && c->pointer_focus_surface == s->obj_id ? s->win_id : 0;
            c->resize_press_serial = serial;
        }
        if (comp->legacy_wine_popups && ev->u2 && c->pointer_focus_surface == s->obj_id &&
            (ev->u1 == DISPLAY_BTN_LEFT || ev->u1 == DISPLAY_BTN_RIGHT)) {
            c->popup_press.surface_id = s->obj_id;
            c->popup_press.win_id = s->win_id;
            c->popup_press.time_ms = now_ms();
            c->popup_press.x = c->pointer_x;
            c->popup_press.y = c->pointer_y;
        }
        for (size_t i = 0; i < c->pointer_count; ++i) {
            uint32_t pid = c->pointer_ids[i];
            WlMsg m;
            msg_begin(&m, pid, 3); // button
            msg_u32(&m, serial);
            msg_u32(&m, ev->time_ms);
            msg_u32(&m, ev->u1);
            msg_u32(&m, ev->u2);
            client_send(c, &m);
            send_pointer_frame(c, pid);
        }
        break;
    }

    case EV_POINTER_AXIS:
        for (size_t i = 0; i < c->pointer_count; ++i) {
            uint32_t pid = c->pointer_ids[i];
            WlObject *po = obj_find(c, pid);
            if (po && po->version >= 8) {
                int32_t v120 = (int32_t)llround(ev->x * 8.0);
                if (v120 != 0) {
                    WlMsg m120;
                    msg_begin(&m120, pid, 9); // wl_pointer.axis_value120
                    msg_u32(&m120, ev->u1);
                    msg_i32(&m120, v120);
                    client_send(c, &m120);
                }
            }
            WlMsg m;
            msg_begin(&m, pid, 4); // axis
            msg_u32(&m, ev->time_ms);
            msg_u32(&m, ev->u1);
            msg_i32(&m, wl_fixed(ev->x));
            client_send(c, &m);
            send_pointer_frame(c, pid);
        }
        break;

    case EV_POINTER_RELATIVE: {
        uint64_t utime = (uint64_t)ev->time_ms * 1000ULL;
        for (size_t i = 0; i < c->object_count; ++i) {
            WlObject *ro = &c->objects[i];
            if (ro->kind != OBJ_RELATIVE_POINTER || !ro->aux_id) continue;
            WlMsg m;
            msg_begin(&m, ro->id, 0); // relative_motion(utime_hi, utime_lo, dx, dy, dx_unaccel, dy_unaccel)
            msg_u32(&m, (uint32_t)(utime >> 32));
            msg_u32(&m, (uint32_t)(utime & 0xFFFFFFFFu));
            msg_i32(&m, wl_fixed(ev->x));
            msg_i32(&m, wl_fixed(ev->y));
            msg_i32(&m, wl_fixed(ev->x));
            msg_i32(&m, wl_fixed(ev->y));
            client_send(c, &m);
            send_pointer_frame(c, ro->aux_id);
        }
        break;
    }

    case EV_POINTER_LOCKED: {
        WlObject *object;
        WlConstraint *lock = pointer_lock_of(c, s->obj_id, &object);
        if (!lock || lock->active == (int)ev->u1) break; // it asked no more meanwhile; or the host would not
        if (ev->u1) {
            lock->active = 1;
            WlMsg m;
            msg_begin(&m, object->id, 0); // zwp_locked_pointer_v1.locked
            client_send(c, &m);
        } else {
            pointer_unlocked(c, object);
            if (!object->aux_id) report_pointer_lock(c, s, 0);
        }
        break;
    }

    case EV_SCROLL_PRECISE: {
        // ev->x = dx, ev->y = dy (Wayland positive down/right), u1 = phase, u2 = momentum, u3 = is_precise
        uint32_t src = ev->u3 ? 1u : 0u; // WL_POINTER_AXIS_SOURCE_FINGER (1) vs WHEEL (0)
        for (size_t i = 0; i < c->pointer_count; ++i) {
            uint32_t pid = c->pointer_ids[i];
            WlMsg ms;
            msg_begin(&ms, pid, 6); // wl_pointer.axis_source
            msg_u32(&ms, src);
            client_send(c, &ms);
            if (ev->y != 0.0) {
                WlObject *po = obj_find(c, pid);
                if (po && po->version >= 8 && !ev->u3) {
                    int32_t v120 = (int32_t)llround(ev->y * 8.0);
                    if (v120 != 0) {
                        WlMsg m120;
                        msg_begin(&m120, pid, 9); // wl_pointer.axis_value120
                        msg_u32(&m120, DISPLAY_AXIS_VERTICAL);
                        msg_i32(&m120, v120);
                        client_send(c, &m120);
                    }
                }
                WlMsg m;
                msg_begin(&m, pid, 4); // vertical axis
                msg_u32(&m, ev->time_ms);
                msg_u32(&m, DISPLAY_AXIS_VERTICAL);
                msg_i32(&m, wl_fixed(ev->y));
                client_send(c, &m);
            }
            if (ev->x != 0.0) {
                WlObject *po = obj_find(c, pid);
                if (po && po->version >= 8 && !ev->u3) {
                    int32_t v120 = (int32_t)llround(ev->x * 8.0);
                    if (v120 != 0) {
                        WlMsg m120;
                        msg_begin(&m120, pid, 9); // wl_pointer.axis_value120
                        msg_u32(&m120, DISPLAY_AXIS_HORIZONTAL);
                        msg_i32(&m120, v120);
                        client_send(c, &m120);
                    }
                }
                WlMsg m;
                msg_begin(&m, pid, 4); // horizontal axis
                msg_u32(&m, ev->time_ms);
                msg_u32(&m, DISPLAY_AXIS_HORIZONTAL);
                msg_i32(&m, wl_fixed(ev->x));
                client_send(c, &m);
            }
            if (ev->u1 == DISPLAY_PHASE_ENDED || ev->u1 == DISPLAY_PHASE_CANCELLED) {
                WlMsg st;
                msg_begin(&st, pid, 7); // wl_pointer.axis_stop
                msg_u32(&st, ev->time_ms);
                msg_u32(&st, DISPLAY_AXIS_VERTICAL);
                client_send(c, &st);
            }
            send_pointer_frame(c, pid);
        }
        break;
    }

    case EV_GESTURE: {
        // ev->u1 = kind (DISPLAY_GESTURE_*), ev->x = value (scale or angle), ev->u2 = mask, ev->u3 = phase
        for (size_t i = 0; i < c->object_count; ++i) {
            WlObject *go = &c->objects[i];
            if (go->kind == OBJ_PINCH_GESTURE &&
                (ev->u1 == DISPLAY_GESTURE_MAGNIFY || ev->u1 == DISPLAY_GESTURE_ROTATE)) {
                WlMsg m;
                if (ev->u3 == DISPLAY_PHASE_BEGAN) {
                    msg_begin(&m, go->id, 0); // pinch.begin(serial, time, surface, fingers)
                    msg_u32(&m, ++comp->next_serial);
                    msg_u32(&m, ev->time_ms);
                    msg_u32(&m, s->obj_id);
                    msg_u32(&m, 2);
                } else if (ev->u3 == DISPLAY_PHASE_ENDED || ev->u3 == DISPLAY_PHASE_CANCELLED) {
                    msg_begin(&m, go->id, 2); // pinch.end(serial, time, cancelled)
                    msg_u32(&m, ++comp->next_serial);
                    msg_u32(&m, ev->time_ms);
                    msg_u32(&m, ev->u3 == DISPLAY_PHASE_CANCELLED ? 1u : 0u);
                } else {
                    double scale = (ev->u1 == DISPLAY_GESTURE_MAGNIFY) ? (ev->x > 0.0 ? ev->x : 1.0) : 1.0;
                    double rot = (ev->u1 == DISPLAY_GESTURE_ROTATE) ? ev->x : 0.0;
                    msg_begin(&m, go->id, 1); // pinch.update(time, dx, dy, scale, rotation)
                    msg_u32(&m, ev->time_ms);
                    msg_i32(&m, 0);
                    msg_i32(&m, 0);
                    msg_i32(&m, wl_fixed(scale));
                    msg_i32(&m, wl_fixed(rot));
                }
                client_send(c, &m);
            }
        }
        break;
    }

    case EV_FOCUS:
        // The host tells of no key let go of while another program has its keyboard.
        if (!ev->u1) memset(comp->keys_down, 0, sizeof comp->keys_down);
        if (!ev->u1 && c->popup_press.win_id == s->win_id) c->popup_press.surface_id = 0;
        if (!ev->u1 && c->resize_press_window == s->win_id) c->resize_press_window = 0;
        if (ev->u1) {
            keyboard_enter(c, s);
        } else {
            if (c->keyboard_focus_surface == s->obj_id) keyboard_leave(c);
            activate(c, s, 0);
        }
        break;

    case EV_IME_PREEDIT:
    case EV_IME_COMMIT: {
        const WlTextInput *ti = s->obj_id == c->keyboard_focus_surface ? enabled_text_input(c) : NULL;
        if (!ti) break; // for a field that is no more
        char part[WL_TEXT_MAX + 1];
        const char *rest = ev->text;
        do {
            const size_t length = utf8_prefix(rest, WL_TEXT_MAX);
            const int32_t end = (int32_t)length;
            memcpy(part, rest, length);
            part[length] = 0;
            rest += length;
            if (ev->kind == EV_IME_COMMIT) {
                send_ime_text(c, ti, NULL, 0, 0, part);
            } else {
                send_ime_text(c, ti, length ? part : NULL, ev->w < end ? ev->w : end, ev->h < end ? ev->h : end, NULL);
                break; // there is one composition, and what a message takes of it
            }
        } while (*rest);
        break;
    }

    case EV_KEY: {
        if (c->keyboard_focus_surface != s->obj_id) keyboard_enter(c, s); // before the key is counted as held
        if (!key_changes(comp, ev->u1, ev->u2 != 0)) break;
        for (size_t i = 0; i < c->keyboard_count; ++i) {
            uint32_t kid = c->keyboard_ids[i];
            WlMsg md;
            msg_begin(&md, kid, 4); // modifiers
            msg_u32(&md, ++comp->next_serial);
            msg_u32(&md, ev->u3); // depressed
            msg_u32(&md, ev->u4); // latched
            msg_u32(&md, (uint32_t)ev->w); // locked
            msg_u32(&md, 0);
            client_send(c, &md);

            WlMsg k;
            msg_begin(&k, kid, 3); // key
            msg_u32(&k, ++comp->next_serial);
            msg_u32(&k, ev->time_ms);
            msg_u32(&k, ev->u1); // linux keycode
            msg_u32(&k, ev->u2); // 0=released, 1=pressed
            client_send(c, &k);
        }
        break;
    }

    case EV_MINIMIZED:
        if (s->xdg_toplevel_id && s->minimized != (int)ev->u1) {
            s->minimized = (int)ev->u1;
            // The next configure tells the client it can restore its toplevel.
            if (!s->minimized) configure_toplevel(c, s, s->width, s->height);
        }
        break;

    case EV_CONFIGURE:
        if (s->xdg_toplevel_id && ev->w > 0 && ev->h > 0) {
            s->width = ev->w;
            s->height = ev->h;
            s->maximized = (int)ev->u1;
            s->resizing = (int)ev->u2;
            if (!s->minimized) s->resize_serial = configure_toplevel(c, s, ev->w, ev->h);
        }
        break;

    case EV_CLOSE:
        if (s->xdg_toplevel_id) {
            WlMsg cl;
            msg_begin(&cl, s->xdg_toplevel_id, 1); // xdg_toplevel.close
            client_send(c, &cl);
        }
        break;

    case EV_CLIPBOARD_CHANGED:
    case EV_SCALE_CHANGED:
        break;

    case EV_DROP_FILES: {
        uint32_t serial = ++comp->next_serial;
        uint32_t tms = ev->time_ms ? ev->time_ms : now_ms();
        for (size_t i = 0; i < c->data_device_count; ++i) {
            uint32_t ddid = c->data_device_ids[i];
            WlObject *ddo = obj_find(c, ddid);
            uint32_t ddver = ddo ? ddo->version : 1;
            uint32_t offer_id = 0xff000000u + (c->next_server_id++);
            char *files = strdup(ev->text);
            if (!files || !obj_add(c, offer_id, OBJ_DATA_OFFER, ddver, files)) {
                free(files);
                break;
            }

            WlMsg m;
            msg_begin(&m, ddid, 0); // wl_data_device.data_offer(new_id)
            msg_u32(&m, offer_id);
            client_send(c, &m);

            msg_begin(&m, offer_id, 0); // wl_data_offer.offer("text/uri-list")
            msg_str(&m, "text/uri-list");
            client_send(c, &m);

            msg_begin(&m, offer_id, 0); // wl_data_offer.offer("text/plain;charset=utf-8")
            msg_str(&m, "text/plain;charset=utf-8");
            client_send(c, &m);

            if (ddver >= 3) {
                msg_begin(&m, offer_id, 1); // wl_data_offer.source_actions(copy = 1)
                msg_u32(&m, 1u);
                client_send(c, &m);
                msg_begin(&m, offer_id, 2); // wl_data_offer.action(copy = 1)
                msg_u32(&m, 1u);
                client_send(c, &m);
            }

            msg_begin(&m, ddid, 1); // wl_data_device.enter(serial, surface, x, y, offer)
            msg_u32(&m, serial);
            msg_u32(&m, s->obj_id);
            msg_i32(&m, wl_fixed(ev->x));
            msg_i32(&m, wl_fixed(ev->y));
            msg_u32(&m, offer_id);
            client_send(c, &m);

            msg_begin(&m, ddid, 3); // wl_data_device.motion(time, x, y)
            msg_u32(&m, tms);
            msg_i32(&m, wl_fixed(ev->x));
            msg_i32(&m, wl_fixed(ev->y));
            client_send(c, &m);

            msg_begin(&m, ddid, 4); // wl_data_device.drop()
            client_send(c, &m);

            msg_begin(&m, ddid, 2); // wl_data_device.leave()
            client_send(c, &m);
        }
        break;
    }
    }
    client_flush(c);
}

// ============================================================================
// Thread-Safe Callback Pushers (invoked by Cocoa / Win32 UI thread)
// ============================================================================

// The queue is the callers' and the runner's, which may be other threads (WaylandIo.lock).
static void wake_compositor(WaylandCompositor *comp) {
    if (comp->io.wake) comp->io.wake(comp->io.ctx);
}

static void lock_events(WaylandCompositor *comp) {
    if (comp->io.lock) comp->io.lock(comp->io.ctx);
}

static void unlock_events(WaylandCompositor *comp) {
    if (comp->io.unlock) comp->io.unlock(comp->io.ctx);
}

// What only the last of says something is one event; every other waits, however many they are: a release
// or a text that got lost would be missed for good. Takes ev->text.
static void push_event(WaylandCompositor *comp, const HostEvent *ev) {
    int merged = 0;
    lock_events(comp);
    HostEvent *last = comp->ev_count ? &comp->ev_queue[comp->ev_count - 1] : NULL;
    if (last && last->kind == ev->kind && last->win_id == ev->win_id) {
        if (ev->kind == EV_POINTER_MOTION || ev->kind == EV_CONFIGURE || ev->kind == EV_CLIPBOARD_CHANGED) {
            *last = *ev;
            merged = 1;
        } else if (ev->kind == EV_POINTER_RELATIVE || (ev->kind == EV_POINTER_AXIS && last->u1 == ev->u1)) {
            last->x += ev->x;
            last->y += ev->y;
            last->time_ms = ev->time_ms;
            merged = 1;
        }
    }
    HostEvent *queue = comp->ev_queue;
    if (!merged && comp->ev_count == comp->ev_capacity) {
        size_t capacity = comp->ev_capacity ? comp->ev_capacity * 2 : 64;
        HostEvent *more = realloc(comp->ev_queue, capacity * sizeof(*more));
        if (more) {
            comp->ev_queue = more;
            comp->ev_capacity = capacity;
        }
        queue = more;
    }
    if (!merged && queue) queue[comp->ev_count++] = *ev;
    else if (!merged) free(ev->text); // no memory for it
    unlock_events(comp);
    if (!merged) wake_compositor(comp);
}

static void cb_pointer_motion(void *ctx, uint32_t win_id, double x, double y, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_POINTER_MOTION, .win_id = win_id, .x = x, .y = y, .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_pointer_button(void *ctx, uint32_t win_id, uint32_t btn, uint32_t pressed, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_POINTER_BUTTON, .win_id = win_id, .u1 = btn, .u2 = pressed, .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_pointer_axis(void *ctx, uint32_t win_id, uint32_t axis, double value, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_POINTER_AXIS, .win_id = win_id, .u1 = axis, .x = value, .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_pointer_leave(void *ctx, uint32_t win_id) {
    HostEvent ev = {.kind = EV_POINTER_LEAVE, .win_id = win_id};
    push_event(ctx, &ev);
}

static void cb_pointer_relative(void *ctx, uint32_t win_id, double dx, double dy, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_POINTER_RELATIVE, .win_id = win_id, .x = dx, .y = dy, .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_pointer_locked(void *ctx, uint32_t win_id, int held) {
    HostEvent ev = {.kind = EV_POINTER_LOCKED, .win_id = win_id, .u1 = held != 0};
    push_event(ctx, &ev);
}

static void cb_scroll_precise(void *ctx, uint32_t win_id, double dx, double dy, uint32_t phase,
                              uint32_t momentum, int is_precise, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_SCROLL_PRECISE, .win_id = win_id, .x = dx, .y = dy,
                    .u1 = phase, .u2 = momentum, .u3 = (uint32_t)(is_precise != 0), .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_gesture(void *ctx, uint32_t win_id, uint32_t kind, double value, uint32_t mask,
                       uint32_t phase, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_GESTURE, .win_id = win_id, .x = value,
                    .u1 = kind, .u2 = mask, .u3 = phase, .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_key(void *ctx, uint32_t win_id, uint32_t keycode, uint32_t pressed,
                   uint32_t dep, uint32_t lat, uint32_t lck, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_KEY, .win_id = win_id, .u1 = keycode, .u2 = pressed,
                    .u3 = dep, .u4 = lat, .w = (int32_t)lck, .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_ime_preedit(void *ctx, uint32_t win_id, const char *utf8, int32_t cbegin, int32_t cend) {
    HostEvent ev = {.kind = EV_IME_PREEDIT, .win_id = win_id, .w = cbegin, .h = cend, .text = strdup(utf8 ? utf8 : "")};
    if (ev.text) push_event(ctx, &ev);
}

static void cb_ime_commit(void *ctx, uint32_t win_id, const char *utf8) {
    if (!utf8 || !*utf8) return;
    HostEvent ev = {.kind = EV_IME_COMMIT, .win_id = win_id, .text = strdup(utf8)};
    if (ev.text) push_event(ctx, &ev);
}

static void cb_focus(void *ctx, uint32_t win_id, int focused) {
    HostEvent ev = {.kind = EV_FOCUS, .win_id = win_id, .u1 = (uint32_t)(focused ? 1 : 0)};
    push_event(ctx, &ev);
}

static void cb_minimized(void *ctx, uint32_t win_id, int minimized) {
    HostEvent ev = {.kind = EV_MINIMIZED, .win_id = win_id, .u1 = (uint32_t)(minimized != 0)};
    push_event(ctx, &ev);
}

static void cb_configure(void *ctx, uint32_t win_id, int32_t w, int32_t h, int maximized, int resizing) {
    HostEvent ev = {.kind = EV_CONFIGURE, .win_id = win_id, .w = w, .h = h,
                    .u1 = (uint32_t)(maximized ? 1 : 0), .u2 = (uint32_t)(resizing ? 1 : 0)};
    push_event(ctx, &ev);
}

static void cb_close(void *ctx, uint32_t win_id) {
    HostEvent ev = {.kind = EV_CLOSE, .win_id = win_id};
    push_event(ctx, &ev);
}

static void cb_clipboard_changed(void *ctx) {
    HostEvent ev = {.kind = EV_CLIPBOARD_CHANGED};
    push_event(ctx, &ev);
}

static void cb_drop_files(void *ctx, uint32_t win_id, double x, double y, const char *uri_list) {
    if (!uri_list || !*uri_list) return;
    HostEvent ev = {.kind = EV_DROP_FILES, .win_id = win_id, .x = x, .y = y, .time_ms = now_ms(), .text = strdup(uri_list)};
    if (ev.text) push_event(ctx, &ev);
}

static void cb_scale_changed(void *ctx, int32_t scale, int32_t width, int32_t height) {
    if (scale < 1) scale = 1;
    HostEvent ev = {.kind = EV_SCALE_CHANGED, .u1 = (uint32_t)scale, .w = width, .h = height};
    push_event(ctx, &ev);
}

// ============================================================================
// Public Compositor API
// ============================================================================

WaylandCompositor *wayland_compositor_new(const HostDisplayHal *hal, const WaylandIo *io,
                                          const WaylandOptions *options) {
    if (!hal || !io) return NULL;
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    if (!comp) return NULL;
    comp->io = *io;
    comp->hal = *hal;
    comp->clip_read.file = -1;
    comp->selections[SELECTION_CLIPBOARD] = (WlSelection){.host = 1, .serial = ++comp->next_serial};
    comp->legacy_wine_popups = options && options->legacy_wine_popups;
    wl_debug = options && options->debug;
    comp->keymap_fd = create_keymap_fd(&comp->io, &comp->keymap_size);
    comp->dmabuf_table_fd =
        comp->io.memory_file ? comp->io.memory_file(comp->io.ctx, dmabuf_formats, sizeof(dmabuf_formats)) : -1;
    comp->dmabuf_table_size = (uint32_t)sizeof(dmabuf_formats);
    return comp;
}

void wayland_compositor_callbacks(WaylandCompositor *comp, HostDisplayCallbacks *out) {
    *out = (HostDisplayCallbacks){
        .ctx = comp,
        .on_pointer_motion   = cb_pointer_motion,
        .on_pointer_relative = cb_pointer_relative,
        .on_pointer_locked   = cb_pointer_locked,
        .on_pointer_button   = cb_pointer_button,
        .on_pointer_axis     = cb_pointer_axis,
        .on_scroll_precise   = cb_scroll_precise,
        .on_gesture          = cb_gesture,
        .on_pointer_leave    = cb_pointer_leave,
        .on_key            = cb_key,
        .on_ime_preedit    = cb_ime_preedit,
        .on_ime_commit     = cb_ime_commit,
        .on_focus             = cb_focus,
        .on_minimized         = cb_minimized,
        .on_configure         = cb_configure,
        .on_close             = cb_close,
        .on_clipboard_changed = cb_clipboard_changed,
        .on_drop_files        = cb_drop_files,
        .on_scale_changed     = cb_scale_changed,
    };
}

int wayland_compositor_add_client(WaylandCompositor *comp, int64_t conn) {
    size_t slot = WL_MAX_CLIENTS;
    for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
        if (!comp->clients[i]) { slot = i; break; }
    }
    WlClient *c = slot == WL_MAX_CLIENTS ? NULL : calloc(1, sizeof(*c));
    if (!c) {
        comp->io.close(comp->io.ctx, conn);
        return -1;
    }
    c->comp = comp;
    c->conn = conn;
    obj_add(c, 1, OBJ_DISPLAY, 1, NULL);
    comp->clients[slot] = c;
    return 0;
}

static int flush_due_frame_callbacks(WaylandCompositor *comp) {
    uint32_t t = now_ms();
    int min_wait = -1; // no frame callback pending
    for (size_t ci = 0; ci < WL_MAX_CLIENTS; ++ci) {
        WlClient *c = comp->clients[ci];
        if (!c || c->dead) continue;
        int sent = 0;
        for (size_t oi = 0; oi < c->object_count; ++oi) {
            if (c->objects[oi].kind != OBJ_SURFACE || !c->objects[oi].data) continue;
            WlSurface *s = c->objects[oi].data;
            if (!s->pending_frame_cb) continue;
            uint32_t elapsed = t - s->last_frame_ms;
            if (s->last_frame_ms == 0 || elapsed >= 8u) {
                uint32_t cb = s->pending_frame_cb;
                s->pending_frame_cb = 0;
                s->last_frame_ms = t;
                send_callback_done(c, cb, t);
                sent = 1;
            } else {
                int rem = (int)(8u - elapsed);
                if (rem < 1) rem = 1;
                if (min_wait < 0 || rem < min_wait) min_wait = rem;
            }
        }
        if (sent) client_flush(c);
    }
    return min_wait;
}

int wayland_compositor_dispatch(WaylandCompositor *comp) {
    for (;;) {
        lock_events(comp);
        HostEvent *events = comp->ev_queue;
        const size_t count = comp->ev_count;
        comp->ev_queue = NULL;
        comp->ev_count = comp->ev_capacity = 0;
        unlock_events(comp);
        for (size_t i = 0; i < count; ++i) {
            dispatch_host_event(comp, &events[i]);
            free(events[i].text);
        }
        free(events);
        if (!count) break;
    }
    read_clipboard(comp);
    continue_pastes(comp);
    for (size_t ci = 0; ci < WL_MAX_CLIENTS; ++ci) {
        WlClient *c = comp->clients[ci];
        if (!c) continue;
        client_flush(c);
        // What a client sent so far, but at most a buffer's worth of reads before the others' turn.
        for (int reads = 0; reads < 16 && !c->dead && client_read(c); ++reads) {}
        if (c->dead) {
            client_destroy(c);
            comp->clients[ci] = NULL;
        }
    }
    return flush_due_frame_callbacks(comp);
}

size_t wayland_compositor_watched(const WaylandCompositor *comp, WaylandWatch *out, size_t capacity) {
    size_t count = 0;
    if (comp->clip_read.file >= 0 && count < capacity)
        out[count++] = (WaylandWatch){.file = comp->clip_read.file};
    for (const WlPaste *paste = comp->pastes; paste && count < capacity / 2; paste = paste->next)
        out[count++] = (WaylandWatch){.file = paste->file, .writing = 1};
    for (size_t i = 0; i < WL_MAX_CLIENTS && count < capacity; ++i) {
        const WlClient *c = comp->clients[i];
        if (c) out[count++] = (WaylandWatch){.file = c->conn, .writing = c->out_len > 0};
    }
    return count;
}

void wayland_compositor_free(WaylandCompositor *comp) {
    if (!comp) return;
    clip_read_reset(comp);
    while (comp->pastes) {
        WlPaste *paste = comp->pastes;
        comp->pastes = paste->next;
        paste_free(comp, paste);
    }
    for (size_t i = 0; i < comp->ev_count; ++i) free(comp->ev_queue[i].text);
    free(comp->ev_queue);
    for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
        if (comp->clients[i]) {
            client_destroy(comp->clients[i]);
            comp->clients[i] = NULL;
        }
    }
    if (comp->keymap_fd >= 0) comp->io.close(comp->io.ctx, comp->keymap_fd);
    if (comp->dmabuf_table_fd >= 0) comp->io.close(comp->io.ctx, comp->dmabuf_table_fd);
    free(comp);
}

static void put_u32_array(SnapshotWriter *out, const uint32_t *arr, size_t count) {
    snapshot_put_u32(out, (uint32_t)count);
    for (size_t i = 0; i < count; ++i) snapshot_put_u32(out, arr[i]);
}

static void get_u32_array(SnapshotReader *in, uint32_t *arr, size_t cap, size_t *out_count) {
    uint32_t n = snapshot_get_u32(in);
    *out_count = n < cap ? n : cap;
    for (uint32_t i = 0; i < n; ++i) {
        uint32_t v = snapshot_get_u32(in);
        if (i < cap) arr[i] = v;
    }
}

static uint64_t f64_bits(double v) {
    uint64_t u = 0;
    memcpy(&u, &v, sizeof(u));
    return u;
}

static double f64_from_bits(uint64_t u) {
    double v = 0;
    memcpy(&v, &u, sizeof(v));
    return v;
}

static void put_rect(SnapshotWriter *out, WlRect r) {
    snapshot_put_u32(out, (uint32_t)r.x);
    snapshot_put_u32(out, (uint32_t)r.y);
    snapshot_put_u32(out, (uint32_t)r.width);
    snapshot_put_u32(out, (uint32_t)r.height);
}

static WlRect get_rect(SnapshotReader *in) {
    WlRect r;
    r.x = (int32_t)snapshot_get_u32(in);
    r.y = (int32_t)snapshot_get_u32(in);
    r.width = (int32_t)snapshot_get_u32(in);
    r.height = (int32_t)snapshot_get_u32(in);
    return r;
}

static void put_text_state(SnapshotWriter *out, const WlTextState *state) {
    snapshot_put_u8(out, (uint8_t)state->enabled);
    snapshot_put_u8(out, (uint8_t)state->has_caret);
    put_rect(out, state->caret);
    snapshot_put_u32(out, state->hint);
    snapshot_put_u32(out, state->purpose);
}

static WlTextState get_text_state(SnapshotReader *in) {
    WlTextState state;
    state.enabled = snapshot_get_u8(in) != 0;
    state.has_caret = snapshot_get_u8(in) != 0;
    state.caret = get_rect(in);
    state.hint = snapshot_get_u32(in);
    state.purpose = snapshot_get_u32(in);
    return state;
}

typedef struct {
    WlObjKind kind;
    const char *iface;
    uint32_t max_version;
} WlObjIfaceSpec;

static const WlObjIfaceSpec kWlObjIfaces[] = {
    {OBJ_DISPLAY,              "wl_display",                      1},
    {OBJ_REGISTRY,             "wl_registry",                     1},
    {OBJ_CALLBACK,             "wl_callback",                     1},
    {OBJ_COMPOSITOR,           "wl_compositor",                   4},
    {OBJ_SURFACE,              "wl_surface",                      4},
    {OBJ_REGION,               "wl_region",                       1},
    {OBJ_SHM,                  "wl_shm",                          1},
    {OBJ_SHM_POOL,             "wl_shm_pool",                     1},
    {OBJ_BUFFER,               "wl_buffer",                       1},
    {OBJ_XDG_WM_BASE,          "xdg_wm_base",                     5},
    {OBJ_XDG_POSITIONER,       "xdg_positioner",                  5},
    {OBJ_XDG_SURFACE,          "xdg_surface",                     5},
    {OBJ_XDG_TOPLEVEL,         "xdg_toplevel",                    5},
    {OBJ_XDG_POPUP,            "xdg_popup",                       5},
    {OBJ_SEAT,                 "wl_seat",                         8},
    {OBJ_POINTER,              "wl_pointer",                      8},
    {OBJ_KEYBOARD,             "wl_keyboard",                     8},
    {OBJ_TOUCH,                "wl_touch",                        8},
    {OBJ_OUTPUT,               "wl_output",                       3},
    {OBJ_SUBCOMPOSITOR,        "wl_subcompositor",                1},
    {OBJ_SUBSURFACE,           "wl_subsurface",                   1},
    {OBJ_DATA_MGR,             "wl_data_device_manager",          3},
    {OBJ_DATA_DEVICE,          "wl_data_device",                  3},
    {OBJ_DATA_SOURCE,          "wl_data_source",                  3},
    {OBJ_DATA_OFFER,           "wl_data_offer",                   3},
    {OBJ_DECORATION_MGR,       "zxdg_decoration_manager_v1",      1},
    {OBJ_DECORATION,           "zxdg_toplevel_decoration_v1",     1},
    {OBJ_VIEWPORTER,           "wp_viewporter",                   1},
    {OBJ_VIEWPORT,             "wp_viewport",                     1},
    {OBJ_FRACTIONAL_SCALE_MGR, "wp_fractional_scale_manager_v1",  1},
    {OBJ_FRACTIONAL_SCALE,     "wp_fractional_scale_v1",          1},
    {OBJ_TEXT_INPUT_MGR_V3,    "zwp_text_input_manager_v3",       1},
    {OBJ_TEXT_INPUT_V3,        "zwp_text_input_v3",               1},
    {OBJ_POINTER_CONSTRAINTS,  "zwp_pointer_constraints_v1",      1},
    {OBJ_POINTER_CONSTRAINT,   "zwp_pointer_constraint_v1",       1},
    {OBJ_RELATIVE_POINTER_MGR, "zwp_relative_pointer_manager_v1", 1},
    {OBJ_RELATIVE_POINTER,     "zwp_relative_pointer_v1",         1},
    {OBJ_DMABUF,               "zwp_linux_dmabuf_v1",             4},
    {OBJ_DMABUF_PARAMS,        "zwp_linux_buffer_params_v1",      3},
    {OBJ_CURSOR_SHAPE_MGR,     "wp_cursor_shape_manager_v1",      1},
    {OBJ_CURSOR_SHAPE_DEV,     "wp_cursor_shape_device_v1",       1},
    {OBJ_POINTER_GESTURES,     "zwp_pointer_gestures_v1",         1},
    {OBJ_PINCH_GESTURE,        "zwp_pointer_gesture_pinch_v1",    1},
    {OBJ_SWIPE_GESTURE,        "zwp_pointer_gesture_swipe_v1",    1},
    {OBJ_LAYER_SHELL,          "zwlr_layer_shell_v1",             4},
    {OBJ_LAYER_SURFACE,        "zwlr_layer_surface_v1",           4},
    {OBJ_PRIMARY_SELECTION_MGR,    "zwp_primary_selection_device_manager_v1", 1},
    {OBJ_PRIMARY_SELECTION_DEVICE, "zwp_primary_selection_device_v1",         1},
    {OBJ_PRIMARY_SELECTION_SOURCE, "zwp_primary_selection_source_v1",         1},
    {OBJ_PRIMARY_SELECTION_OFFER,  "zwp_primary_selection_offer_v1",          1},
    {OBJ_XDG_ACTIVATION,           "xdg_activation_v1",                       1},
    {OBJ_XDG_ACTIVATION_TOKEN,     "xdg_activation_token_v1",                 1},
    {OBJ_TOPLEVEL_ICON_MGR,        "xdg_toplevel_icon_manager_v1",            1},
    {OBJ_TOPLEVEL_ICON,            "xdg_toplevel_icon_v1",                    1},
    {OBJ_IDLE_INHIBIT_MGR,         "zwp_idle_inhibit_manager_v1",             1},
    {OBJ_IDLE_INHIBITOR,           "zwp_idle_inhibitor_v1",                   1},
    {OBJ_DMABUF_FEEDBACK,      "zwp_linux_dmabuf_feedback_v1",    4},
    {OBJ_WL_DRM,               "wl_drm",                          2},
};

static const WlObjIfaceSpec *wl_iface_by_kind(WlObjKind kind) {
    for (size_t i = 0; i < sizeof(kWlObjIfaces) / sizeof(kWlObjIfaces[0]); ++i)
        if (kWlObjIfaces[i].kind == kind) return &kWlObjIfaces[i];
    return NULL;
}

static const WlObjIfaceSpec *wl_iface_by_name(const char *iface) {
    if (!iface || !iface[0]) return NULL;
    for (size_t i = 0; i < sizeof(kWlObjIfaces) / sizeof(kWlObjIfaces[0]); ++i)
        if (strcmp(kWlObjIfaces[i].iface, iface) == 0) return &kWlObjIfaces[i];
    return NULL;
}

enum {
    // Top-level compositor TLVs
    WL_TAG_COMP_HEADER = 1,
    WL_TAG_CLIENT = 2,
    WL_TAG_SELECTION = 3,

    // Per-client TLVs
    WL_CTAG_CONN = 1,
    WL_CTAG_BUFFERS = 2,
    WL_CTAG_IN_FDS = 3,
    WL_CTAG_INPUT_STATE = 4,
    WL_CTAG_OBJECT = 5,
    WL_CTAG_POPUP_PRESS = SNAPSHOT_TLV_SKIPPABLE | 1,

    // Per-object TLVs
    WL_OTAG_META = 1,
    WL_OTAG_SHM_POOL = 2,
    WL_OTAG_BUFFER = 3,
    WL_OTAG_SURFACE = 4,
    WL_OTAG_POSITIONER = 5,
    WL_OTAG_DATA_SOURCE = 6,
    WL_OTAG_TEXT_INPUT = 7,
    WL_OTAG_DMABUF_PARAMS = 8,
    WL_OTAG_CONSTRAINT = 9,
    WL_OTAG_LAST_FRAME = SNAPSHOT_TLV_SKIPPABLE | 2,
    WL_OTAG_BUFFER_POOL = SNAPSHOT_TLV_SKIPPABLE | 3,
};

int wayland_compositor_snapshot_save(const WaylandCompositor *comp, SnapshotWriter *out,
                                     const WaylandSnapshotOps *ops) {
    if (!comp || !out || !ops || !ops->save_conn || !ops->save_file) return -LINUX_EINVAL;

    size_t hdr = snapshot_tlv_open(out, WL_TAG_COMP_HEADER);
    snapshot_put_u32(out, comp->next_win_id);
    snapshot_put_u32(out, comp->next_serial);
    snapshot_put_u32(out, comp->next_server_id);
    snapshot_tlv_close(out, hdr);

    uint32_t saved = 0, owners[SELECTIONS] = {WL_MAX_CLIENTS, WL_MAX_CLIENTS};
    for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
        const WlClient *c = comp->clients[i];
        if (!c || c->dead) continue;

        for (int which = 0; which < SELECTIONS; ++which)
            if (comp->selections[which].owner == c) owners[which] = saved;
        ++saved;
        size_t cl_rec = snapshot_tlv_open(out, WL_TAG_CLIENT);

        size_t conn_rec = snapshot_tlv_open(out, WL_CTAG_CONN);
        int err = ops->save_conn(ops->ctx, c->conn, out);
        if (err) return err;
        snapshot_tlv_close(out, conn_rec);

        size_t buf_rec = snapshot_tlv_open(out, WL_CTAG_BUFFERS);
        snapshot_put_u32(out, (uint32_t)c->in_len);
        if (c->in_len) snapshot_put_bytes(out, c->in_buf, c->in_len);
        snapshot_put_u32(out, (uint32_t)c->out_len);
        if (c->out_len) snapshot_put_bytes(out, c->out_buf, c->out_len);
        snapshot_put_u32(out, c->next_server_id);
        snapshot_tlv_close(out, buf_rec);

        if (c->in_fd_count > 0) {
            size_t fds_rec = snapshot_tlv_open(out, WL_CTAG_IN_FDS);
            snapshot_put_u32(out, (uint32_t)c->in_fd_count);
            for (size_t k = 0; k < c->in_fd_count; ++k) {
                int64_t f = c->in_fds[(c->in_fd_head + k) % WL_FD_QUEUE];
                int ferr = ops->save_file(ops->ctx, f, out);
                if (ferr) return ferr;
            }
            snapshot_tlv_close(out, fds_rec);
        }

        size_t inp_rec = snapshot_tlv_open(out, WL_CTAG_INPUT_STATE);
        snapshot_put_u32(out, c->pointer_focus_surface);
        snapshot_put_u64(out, f64_bits(c->pointer_x));
        snapshot_put_u64(out, f64_bits(c->pointer_y));
        snapshot_put_u32(out, c->resize_press_window);
        snapshot_put_u32(out, c->resize_press_serial);
        snapshot_put_u32(out, c->keyboard_focus_surface);
        put_u32_array(out, c->pointer_ids, c->pointer_count);
        put_u32_array(out, c->keyboard_ids, c->keyboard_count);
        put_u32_array(out, c->text_input_ids, c->text_input_count);
        put_u32_array(out, c->data_device_ids, c->data_device_count);
        put_u32_array(out, c->output_ids, c->output_count);
        snapshot_tlv_close(out, inp_rec);

        if (c->popup_press.surface_id || c->popup_press.win_id) {
            size_t pp_rec = snapshot_tlv_open(out, WL_CTAG_POPUP_PRESS);
            snapshot_put_u32(out, c->popup_press.surface_id);
            snapshot_put_u32(out, c->popup_press.win_id);
            snapshot_put_u32(out, c->popup_press.time_ms);
            snapshot_put_u64(out, f64_bits(c->popup_press.x));
            snapshot_put_u64(out, f64_bits(c->popup_press.y));
            snapshot_tlv_close(out, pp_rec);
        }

        for (size_t j = 0; j < c->object_count; ++j) {
            const WlObject *o = &c->objects[j];
            const WlObjIfaceSpec *spec = wl_iface_by_kind(o->kind);
            if (!spec) return -LINUX_ENOTSUP;

            size_t obj_rec = snapshot_tlv_open(out, WL_CTAG_OBJECT);

            size_t meta_rec = snapshot_tlv_open(out, WL_OTAG_META);
            snapshot_put_u32(out, o->id);
            snapshot_put_string(out, spec->iface);
            snapshot_put_u32(out, o->version);
            snapshot_put_u32(out, o->aux_id);
            snapshot_tlv_close(out, meta_rec);

            if (o->data) {
                if (o->kind == OBJ_SHM_POOL) {
                    const WlShmPool *p = o->data;
                    size_t rec = snapshot_tlv_open(out, WL_OTAG_SHM_POOL);
                    snapshot_put_u64(out, (uint64_t)p->size);
                    int ferr = ops->save_file(ops->ctx, p->file, out);
                    if (ferr) return ferr;
                    snapshot_tlv_close(out, rec);
                } else if (o->kind == OBJ_BUFFER) {
                    const WlBuffer *b = o->data;
                    uint32_t pool_id = 0;
                    for (size_t k = 0; k < c->object_count; ++k) {
                        if (c->objects[k].kind == OBJ_SHM_POOL && c->objects[k].data == b->pool) {
                            pool_id = c->objects[k].id;
                            break;
                        }
                    }
                    size_t rec = snapshot_tlv_open(out, WL_OTAG_BUFFER);
                    snapshot_put_u32(out, pool_id);
                    snapshot_put_u32(out, b->gpu_resource);
                    snapshot_put_u32(out, (uint32_t)b->offset);
                    snapshot_put_u32(out, (uint32_t)b->width);
                    snapshot_put_u32(out, (uint32_t)b->height);
                    snapshot_put_u32(out, (uint32_t)b->stride);
                    snapshot_put_u32(out, b->format);
                    snapshot_put_u32(out, b->obj_id);
                    snapshot_tlv_close(out, rec);
                    if (!pool_id && b->pool && !b->gpu_resource && b->pool->file >= 0 && b->pool->size > 0) {
                        size_t prec = snapshot_tlv_open(out, WL_OTAG_BUFFER_POOL);
                        snapshot_put_u64(out, (uint64_t)b->pool->size);
                        int ferr = ops->save_file(ops->ctx, b->pool->file, out);
                        if (ferr) return ferr;
                        snapshot_tlv_close(out, prec);
                    }
                } else if (o->kind == OBJ_SURFACE) {
                    const WlSurface *s = o->data;
                    size_t rec = snapshot_tlv_open(out, WL_OTAG_SURFACE);
                    snapshot_put_u32(out, s->obj_id);
                    snapshot_put_u32(out, s->win_id);
                    uint32_t flags = 0;
                    if (s->has_window) flags |= 1u << 0;
                    if (s->is_xdg) flags |= 1u << 1;
                    if (s->is_popup) flags |= 1u << 2;
                    if (s->is_csd) flags |= 1u << 3;
                    if (s->maximized) flags |= 1u << 4;
                    if (s->fullscreen) flags |= 1u << 5;
                    if (s->activated) flags |= 1u << 6;
                    if (s->minimized) flags |= 1u << 7;
                    if (s->minimize_on_map) flags |= 1u << 8;
                    if (s->resizing) flags |= 1u << 9;
                    if (s->is_subsurface) flags |= 1u << 10;
                    if (s->sub_desync) flags |= 1u << 11;
                    if (s->is_cursor) flags |= 1u << 12;
                    if (s->xdg_configured) flags |= 1u << 13;
                    if (s->has_pending_buffer) flags |= 1u << 14;
                    if (s->title_set) flags |= 1u << 15;
                    if (s->wine_app) flags |= 1u << 16;
                    snapshot_put_u32(out, flags);
                    snapshot_put_u32(out, s->parent_surface_id);
                    snapshot_put_u32(out, (uint32_t)s->sub_x);
                    snapshot_put_u32(out, (uint32_t)s->sub_y);
                    snapshot_put_u32(out, (uint32_t)s->sub_pending_x);
                    snapshot_put_u32(out, (uint32_t)s->sub_pending_y);
                    snapshot_put_u32(out, s->xdg_surface_id);
                    snapshot_put_u32(out, s->xdg_toplevel_id);
                    snapshot_put_u32(out, s->resize_serial);
                    snapshot_put_u32(out, s->pending_ack);
                    snapshot_put_u32(out, s->xdg_popup_id);
                    snapshot_put_u32(out, s->popup_parent_id);
                    put_rect(out, s->popup_rect);
                    snapshot_put_u32(out, s->pending_buffer_id);
                    snapshot_put_u32(out, s->pending_frame_cb);
                    snapshot_put_u32(out, s->last_frame_ms);
                    snapshot_put_u32(out, (uint32_t)s->buffer_scale);
                    put_rect(out, s->vp_source);
                    snapshot_put_u32(out, (uint32_t)s->vp_dst_w);
                    snapshot_put_u32(out, (uint32_t)s->vp_dst_h);
                    snapshot_put_u32(out, (uint32_t)s->width);
                    snapshot_put_u32(out, (uint32_t)s->height);
                    snapshot_put_u32(out, (uint32_t)s->frame_width);
                    snapshot_put_u32(out, (uint32_t)s->frame_height);
                    put_rect(out, s->geometry);
                    put_rect(out, s->pending_geometry);
                    snapshot_put_u32(out, (uint32_t)s->size_limits.min_width);
                    snapshot_put_u32(out, (uint32_t)s->size_limits.min_height);
                    snapshot_put_u32(out, (uint32_t)s->size_limits.max_width);
                    snapshot_put_u32(out, (uint32_t)s->size_limits.max_height);
                    snapshot_put_u32(out, (uint32_t)s->pending_size_limits.min_width);
                    snapshot_put_u32(out, (uint32_t)s->pending_size_limits.min_height);
                    snapshot_put_u32(out, (uint32_t)s->pending_size_limits.max_width);
                    snapshot_put_u32(out, (uint32_t)s->pending_size_limits.max_height);
                    snapshot_put_u32(out, (uint32_t)s->host_policy.limits.min_width);
                    snapshot_put_u32(out, (uint32_t)s->host_policy.limits.min_height);
                    snapshot_put_u32(out, (uint32_t)s->host_policy.limits.max_width);
                    snapshot_put_u32(out, (uint32_t)s->host_policy.limits.max_height);
                    snapshot_put_u8(out, (uint8_t)(s->host_policy.native_resize != 0));
                    snapshot_put_string(out, s->title);
                    snapshot_put_string(out, s->app_id);
                    snapshot_put_u32(out, s->cursor_shape);
                    snapshot_tlv_close(out, rec);

                    if (s->has_window && s->last_pixels && s->last_w > 0 && s->last_h > 0 &&
                        s->last_stride > 0) {
                        size_t fbytes = (size_t)s->last_stride * (size_t)s->last_h;
                        size_t frec = snapshot_tlv_open(out, WL_OTAG_LAST_FRAME);
                        snapshot_put_u32(out, (uint32_t)s->last_w);
                        snapshot_put_u32(out, (uint32_t)s->last_h);
                        snapshot_put_u32(out, (uint32_t)s->last_stride);
                        snapshot_put_u32(out, (uint32_t)s->last_scale);
                        snapshot_put_u8(out, (uint8_t)(s->last_alpha != 0));
                        snapshot_put_bytes(out, s->last_pixels, fbytes);
                        snapshot_tlv_close(out, frec);
                    }
                } else if (o->kind == OBJ_XDG_POSITIONER) {
                    const WlPositioner *pos = o->data;
                    size_t rec = snapshot_tlv_open(out, WL_OTAG_POSITIONER);
                    put_rect(out, pos->size);
                    put_rect(out, pos->anchor_rect);
                    snapshot_put_u32(out, pos->anchor);
                    snapshot_put_u32(out, pos->gravity);
                    snapshot_tlv_close(out, rec);
                } else if (o->kind == OBJ_DATA_SOURCE || o->kind == OBJ_PRIMARY_SELECTION_SOURCE) {
                    const WlDataSource *ds = o->data;
                    size_t rec = snapshot_tlv_open(out, WL_OTAG_DATA_SOURCE);
                    snapshot_put_u32(out, ds->obj_id);
                    snapshot_put_u32(out, (uint32_t)ds->mime_count);
                    for (size_t k = 0; k < ds->mime_count; ++k) snapshot_put_string(out, ds->mimes[k]);
                    snapshot_tlv_close(out, rec);
                } else if (o->kind == OBJ_TEXT_INPUT_V3) {
                    const WlTextInput *ti = o->data;
                    size_t rec = snapshot_tlv_open(out, WL_OTAG_TEXT_INPUT);
                    snapshot_put_u32(out, ti->commit_serial);
                    put_text_state(out, &ti->now);
                    put_text_state(out, &ti->pending);
                    snapshot_tlv_close(out, rec);
                } else if (o->kind == OBJ_POINTER_CONSTRAINT) {
                    const WlConstraint *constraint = o->data;
                    size_t rec = snapshot_tlv_open(out, WL_OTAG_CONSTRAINT);
                    snapshot_put_u8(out, (uint8_t)constraint->confine);
                    snapshot_put_u8(out, (uint8_t)constraint->oneshot);
                    snapshot_put_u8(out, (uint8_t)constraint->active);
                    snapshot_tlv_close(out, rec);
                } else if (o->kind == OBJ_DMABUF_PARAMS) {
                    const WlDmabufParams *dp = o->data;
                    size_t rec = snapshot_tlv_open(out, WL_OTAG_DMABUF_PARAMS);
                    snapshot_put_u32(out, dp->gpu_resource);
                    snapshot_put_u32(out, (uint32_t)dp->stride);
                    snapshot_put_u32(out, (uint32_t)dp->offset);
                    snapshot_tlv_close(out, rec);
                }
            }

            snapshot_tlv_end(out);
            snapshot_tlv_close(out, obj_rec);
        }

        snapshot_tlv_end(out);
        snapshot_tlv_close(out, cl_rec);
    }

    // What a client has copied; what the host's clipboard has is the host's.
    for (int which = 0; which < SELECTIONS; ++which) {
        if (owners[which] == WL_MAX_CLIENTS) continue;
        size_t rec = snapshot_tlv_open(out, WL_TAG_SELECTION);
        snapshot_put_u32(out, (uint32_t)which);
        snapshot_put_u32(out, owners[which]);
        snapshot_put_u32(out, comp->selections[which].source);
        snapshot_put_u32(out, comp->selections[which].serial);
        snapshot_tlv_close(out, rec);
    }

    snapshot_tlv_end(out);
    return out->error;
}

static WlSurface *find_surface_by_id(WlClient *c, uint32_t id) {
    if (!id) return NULL;
    WlObject *o = obj_find(c, id);
    return (o && o->kind == OBJ_SURFACE) ? o->data : NULL;
}

// An object is what its first record says, and has its data once: a snapshot may come from anybody, and a second
// one would leave the data of one kind under another.
static int restore_wl_object(WlClient *c, SnapshotReader *in, const WaylandSnapshotOps *ops,
                             uint32_t *out_buffer_pool_id) {
    if (c->object_count >= WL_MAX_OBJECTS) return -LINUX_ENOSPC;
    WlObject *o = &c->objects[c->object_count++];
    memset(o, 0, sizeof(*o));
    int saw_meta = 0;

    uint16_t tag = 0;
    SnapshotReader val;
    int rc;
    while ((rc = snapshot_tlv_next(in, &tag, &val)) > 0) {
        if (tag == WL_OTAG_META) {
            if (saw_meta) return -LINUX_EINVAL;
            o->id = snapshot_get_u32(&val);
            char iface[64];
            snapshot_get_string(&val, iface, sizeof(iface));
            o->version = snapshot_get_u32(&val);
            o->aux_id = snapshot_get_u32(&val);
            if (val.error) return val.error;
            const WlObjIfaceSpec *spec = wl_iface_by_name(iface);
            if (!spec || o->version > spec->max_version) return -LINUX_ENOTSUP;
            o->kind = spec->kind;
            saw_meta = 1;
        } else if (tag == WL_OTAG_SHM_POOL) {
            if (!saw_meta || o->kind != OBJ_SHM_POOL || o->data) return -LINUX_EINVAL;
            WlShmPool *p = calloc(1, sizeof(*p));
            if (!p) return -LINUX_ENOMEM;
            p->size = (size_t)snapshot_get_u64(&val);
            p->refcount = 1;
            p->file = -1;
            o->data = p;
            int ferr = ops->restore_file(ops->ctx, &val, &p->file);
            if (ferr) return ferr;
            if (val.error) return val.error;
            if (p->file >= 0 && p->size > 0 && c->comp->io.map)
                p->mapped = c->comp->io.map(c->comp->io.ctx, p->file, p->size);
        } else if (tag == WL_OTAG_BUFFER) {
            if (!saw_meta || o->kind != OBJ_BUFFER || o->data) return -LINUX_EINVAL;
            WlBuffer *b = calloc(1, sizeof(*b));
            if (!b) return -LINUX_ENOMEM;
            *out_buffer_pool_id = snapshot_get_u32(&val);
            b->gpu_resource = snapshot_get_u32(&val);
            b->offset = (int32_t)snapshot_get_u32(&val);
            b->width = (int32_t)snapshot_get_u32(&val);
            b->height = (int32_t)snapshot_get_u32(&val);
            b->stride = (int32_t)snapshot_get_u32(&val);
            b->format = snapshot_get_u32(&val);
            b->obj_id = snapshot_get_u32(&val);
            o->data = b;
            if (val.error) return val.error;
        } else if (tag == WL_OTAG_BUFFER_POOL) {
            if (!saw_meta || o->kind != OBJ_BUFFER || !o->data) return -LINUX_EINVAL;
            WlBuffer *b = o->data;
            WlShmPool *p = calloc(1, sizeof(*p));
            if (!p) return -LINUX_ENOMEM;
            p->size = (size_t)snapshot_get_u64(&val);
            p->refcount = 1;
            p->file = -1;
            int ferr = ops->restore_file(ops->ctx, &val, &p->file);
            if (ferr || val.error) {
                if (p->file >= 0 && c->comp->io.close) c->comp->io.close(c->comp->io.ctx, p->file);
                free(p);
                return ferr ? ferr : val.error;
            }
            if (p->file >= 0 && p->size > 0 && c->comp->io.map)
                p->mapped = c->comp->io.map(c->comp->io.ctx, p->file, p->size);
            if (b->pool) shm_pool_unref(c->comp, b->pool);
            b->pool = p;
        } else if (tag == WL_OTAG_SURFACE) {
            if (!saw_meta || o->kind != OBJ_SURFACE || o->data) return -LINUX_EINVAL;
            WlSurface *s = calloc(1, sizeof(*s));
            if (!s) return -LINUX_ENOMEM;
            s->obj_id = snapshot_get_u32(&val);
            s->win_id = snapshot_get_u32(&val);
            uint32_t flags = snapshot_get_u32(&val);
            s->has_window = (flags & (1u << 0)) != 0;
            s->is_xdg = (flags & (1u << 1)) != 0;
            s->is_popup = (flags & (1u << 2)) != 0;
            s->is_csd = (flags & (1u << 3)) != 0;
            s->maximized = (flags & (1u << 4)) != 0;
            s->fullscreen = (flags & (1u << 5)) != 0;
            s->activated = (flags & (1u << 6)) != 0;
            s->minimized = (flags & (1u << 7)) != 0;
            s->minimize_on_map = (flags & (1u << 8)) != 0;
            s->resizing = (flags & (1u << 9)) != 0;
            s->is_subsurface = (flags & (1u << 10)) != 0;
            s->sub_desync = (flags & (1u << 11)) != 0;
            s->is_cursor = (flags & (1u << 12)) != 0;
            s->xdg_configured = (flags & (1u << 13)) != 0;
            s->has_pending_buffer = (flags & (1u << 14)) != 0;
            s->title_set = (flags & (1u << 15)) != 0;
            s->wine_app = (flags & (1u << 16)) != 0;
            s->parent_surface_id = snapshot_get_u32(&val);
            s->sub_x = (int32_t)snapshot_get_u32(&val);
            s->sub_y = (int32_t)snapshot_get_u32(&val);
            s->sub_pending_x = (int32_t)snapshot_get_u32(&val);
            s->sub_pending_y = (int32_t)snapshot_get_u32(&val);
            s->xdg_surface_id = snapshot_get_u32(&val);
            s->xdg_toplevel_id = snapshot_get_u32(&val);
            s->resize_serial = snapshot_get_u32(&val);
            s->pending_ack = snapshot_get_u32(&val);
            s->xdg_popup_id = snapshot_get_u32(&val);
            s->popup_parent_id = snapshot_get_u32(&val);
            s->popup_rect = get_rect(&val);
            s->pending_buffer_id = snapshot_get_u32(&val);
            s->pending_frame_cb = snapshot_get_u32(&val);
            s->last_frame_ms = snapshot_get_u32(&val);
            s->buffer_scale = (int32_t)snapshot_get_u32(&val);
            s->vp_source = get_rect(&val);
            s->vp_dst_w = (int32_t)snapshot_get_u32(&val);
            s->vp_dst_h = (int32_t)snapshot_get_u32(&val);
            s->width = (int32_t)snapshot_get_u32(&val);
            s->height = (int32_t)snapshot_get_u32(&val);
            s->frame_width = (int32_t)snapshot_get_u32(&val);
            s->frame_height = (int32_t)snapshot_get_u32(&val);
            s->geometry = get_rect(&val);
            s->pending_geometry = get_rect(&val);
            s->size_limits.min_width = (int32_t)snapshot_get_u32(&val);
            s->size_limits.min_height = (int32_t)snapshot_get_u32(&val);
            s->size_limits.max_width = (int32_t)snapshot_get_u32(&val);
            s->size_limits.max_height = (int32_t)snapshot_get_u32(&val);
            s->pending_size_limits.min_width = (int32_t)snapshot_get_u32(&val);
            s->pending_size_limits.min_height = (int32_t)snapshot_get_u32(&val);
            s->pending_size_limits.max_width = (int32_t)snapshot_get_u32(&val);
            s->pending_size_limits.max_height = (int32_t)snapshot_get_u32(&val);
            s->host_policy.limits.min_width = (int32_t)snapshot_get_u32(&val);
            s->host_policy.limits.min_height = (int32_t)snapshot_get_u32(&val);
            s->host_policy.limits.max_width = (int32_t)snapshot_get_u32(&val);
            s->host_policy.limits.max_height = (int32_t)snapshot_get_u32(&val);
            s->host_policy.native_resize = snapshot_get_u8(&val) != 0;
            snapshot_get_string(&val, s->title, sizeof(s->title));
            snapshot_get_string(&val, s->app_id, sizeof(s->app_id));
            s->cursor_shape = snapshot_get_u32(&val);
            o->data = s;
            if (val.error) return val.error;
        } else if (tag == WL_OTAG_LAST_FRAME) {
            if (!saw_meta || o->kind != OBJ_SURFACE || !o->data) continue;
            WlSurface *s = o->data;
            if (s->last_pixels) return -LINUX_EINVAL;
            s->last_w = (int32_t)snapshot_get_u32(&val);
            s->last_h = (int32_t)snapshot_get_u32(&val);
            s->last_stride = (int32_t)snapshot_get_u32(&val);
            s->last_scale = (int32_t)snapshot_get_u32(&val);
            s->last_alpha = snapshot_get_u8(&val) != 0;
            if (val.error) return val.error;
            if (s->last_w <= 0 || s->last_h <= 0 || s->last_stride < (int64_t)s->last_w * 4) return -LINUX_EINVAL;
            if ((size_t)s->last_stride <= SIZE_MAX / (size_t)s->last_h) {
                size_t fbytes = (size_t)s->last_stride * (size_t)s->last_h;
                s->last_pixels = malloc(fbytes);
                if (!s->last_pixels) return -LINUX_ENOMEM;
                snapshot_get_bytes(&val, s->last_pixels, fbytes);
            }
            if (val.error) return val.error;
        } else if (tag == WL_OTAG_POSITIONER) {
            if (!saw_meta || o->kind != OBJ_XDG_POSITIONER || o->data) return -LINUX_EINVAL;
            WlPositioner *pos = calloc(1, sizeof(*pos));
            if (!pos) return -LINUX_ENOMEM;
            pos->size = get_rect(&val);
            pos->anchor_rect = get_rect(&val);
            pos->anchor = snapshot_get_u32(&val);
            pos->gravity = snapshot_get_u32(&val);
            o->data = pos;
            if (val.error) return val.error;
        } else if (tag == WL_OTAG_DATA_SOURCE) {
            if (!saw_meta || (o->kind != OBJ_DATA_SOURCE && o->kind != OBJ_PRIMARY_SELECTION_SOURCE) || o->data)
                return -LINUX_EINVAL;
            WlDataSource *ds = calloc(1, sizeof(*ds));
            if (!ds) return -LINUX_ENOMEM;
            o->data = ds;
            ds->obj_id = snapshot_get_u32(&val);
            uint32_t mc = snapshot_get_u32(&val);
            for (uint32_t k = 0; k < mc && !val.error; ++k) {
                char mime[256] = "";
                snapshot_get_string(&val, mime, sizeof(mime));
                if (!val.error) source_offer(ds, mime);
            }
            if (val.error) return val.error;
        } else if (tag == WL_OTAG_TEXT_INPUT) {
            if (!saw_meta || o->kind != OBJ_TEXT_INPUT_V3 || o->data) return -LINUX_EINVAL;
            WlTextInput *ti = calloc(1, sizeof(*ti));
            if (!ti) return -LINUX_ENOMEM;
            o->data = ti;
            ti->obj_id = o->id;
            ti->commit_serial = snapshot_get_u32(&val);
            ti->now = get_text_state(&val);
            ti->pending = get_text_state(&val);
            if (val.error) return val.error;
        } else if (tag == WL_OTAG_CONSTRAINT) {
            if (!saw_meta || o->kind != OBJ_POINTER_CONSTRAINT || o->data) return -LINUX_EINVAL;
            WlConstraint *constraint = calloc(1, sizeof(*constraint));
            if (!constraint) return -LINUX_ENOMEM;
            o->data = constraint;
            constraint->confine = snapshot_get_u8(&val) != 0;
            constraint->oneshot = snapshot_get_u8(&val) != 0;
            constraint->active = snapshot_get_u8(&val) != 0;
            if (val.error) return val.error;
        } else if (tag == WL_OTAG_DMABUF_PARAMS) {
            if (!saw_meta || o->kind != OBJ_DMABUF_PARAMS || o->data) return -LINUX_EINVAL;
            WlDmabufParams *dp = calloc(1, sizeof(*dp));
            if (!dp) return -LINUX_ENOMEM;
            dp->gpu_resource = snapshot_get_u32(&val);
            dp->stride = (int32_t)snapshot_get_u32(&val);
            dp->offset = (int32_t)snapshot_get_u32(&val);
            o->data = dp;
            if (val.error) return val.error;
        } else {
            int uerr = snapshot_tlv_unknown(tag);
            if (uerr) return uerr;
        }
    }
    if (rc < 0) return rc;
    return saw_meta ? 0 : -LINUX_EINVAL;
}

static int restore_wl_client(WaylandCompositor *comp, size_t slot, SnapshotReader *in,
                             const WaylandSnapshotOps *ops) {
    WlClient *c = calloc(1, sizeof(*c));
    if (!c) return -LINUX_ENOMEM;
    c->comp = comp;
    c->conn = -1;
    comp->clients[slot] = c;

    uint32_t buffer_pool_ids[WL_MAX_OBJECTS];
    memset(buffer_pool_ids, 0, sizeof(buffer_pool_ids));

    uint16_t tag = 0;
    SnapshotReader val;
    int rc;
    while ((rc = snapshot_tlv_next(in, &tag, &val)) > 0) {
        if (tag == WL_CTAG_CONN) {
            int err = ops->restore_conn(ops->ctx, &val, &c->conn);
            if (err) return err;
            if (val.error) return val.error;
        } else if (tag == WL_CTAG_BUFFERS) {
            uint32_t in_len = snapshot_get_u32(&val);
            if (in_len > sizeof(c->in_buf)) return -LINUX_EINVAL;
            c->in_len = in_len;
            if (in_len) snapshot_get_bytes(&val, c->in_buf, in_len);
            uint32_t out_len = snapshot_get_u32(&val);
            if (out_len > sizeof(c->out_buf)) return -LINUX_EINVAL;
            c->out_len = out_len;
            if (out_len) snapshot_get_bytes(&val, c->out_buf, out_len);
            c->next_server_id = snapshot_get_u32(&val);
            if (val.error) return val.error;
        } else if (tag == WL_CTAG_IN_FDS) {
            uint32_t count = snapshot_get_u32(&val);
            if (val.error || count > WL_FD_QUEUE) return val.error ? val.error : -LINUX_EINVAL;
            c->in_fd_head = 0;
            c->in_fd_count = 0;
            for (uint32_t k = 0; k < count; ++k) {
                int64_t f = -1;
                int ferr = ops->restore_file(ops->ctx, &val, &f);
                if (ferr) return ferr;
                c->in_fds[c->in_fd_count++] = f;
            }
            if (val.error) return val.error;
        } else if (tag == WL_CTAG_INPUT_STATE) {
            c->pointer_focus_surface = snapshot_get_u32(&val);
            c->pointer_x = f64_from_bits(snapshot_get_u64(&val));
            c->pointer_y = f64_from_bits(snapshot_get_u64(&val));
            c->resize_press_window = snapshot_get_u32(&val);
            c->resize_press_serial = snapshot_get_u32(&val);
            c->keyboard_focus_surface = snapshot_get_u32(&val);
            get_u32_array(&val, c->pointer_ids, 8, &c->pointer_count);
            get_u32_array(&val, c->keyboard_ids, 8, &c->keyboard_count);
            get_u32_array(&val, c->text_input_ids, 8, &c->text_input_count);
            get_u32_array(&val, c->data_device_ids, 8, &c->data_device_count);
            get_u32_array(&val, c->output_ids, 4, &c->output_count);
            if (val.error) return val.error;
        } else if (tag == WL_CTAG_POPUP_PRESS) {
            c->popup_press.surface_id = snapshot_get_u32(&val);
            c->popup_press.win_id = snapshot_get_u32(&val);
            c->popup_press.time_ms = snapshot_get_u32(&val);
            c->popup_press.x = f64_from_bits(snapshot_get_u64(&val));
            c->popup_press.y = f64_from_bits(snapshot_get_u64(&val));
            if (val.error) return val.error;
        } else if (tag == WL_CTAG_OBJECT) {
            size_t oi = c->object_count;
            int oerr = restore_wl_object(c, &val, ops, &buffer_pool_ids[oi]);
            if (oerr) return oerr;
        } else {
            int uerr = snapshot_tlv_unknown(tag);
            if (uerr) return uerr;
        }
    }
    if (rc < 0) return rc;
    if (c->conn < 0) return -LINUX_EINVAL;

    for (size_t oi = 0; oi < c->object_count; ++oi) {
        if (c->objects[oi].kind == OBJ_BUFFER && c->objects[oi].data && buffer_pool_ids[oi]) {
            WlBuffer *b = c->objects[oi].data;
            WlObject *po = obj_find(c, buffer_pool_ids[oi]);
            WlShmPool *pool = po && po->kind == OBJ_SHM_POOL ? po->data : NULL;
            if (pool) {
                shm_pool_unref(c->comp, b->pool);
                b->pool = pool;
                pool->refcount++;
            }
        }
        if (c->objects[oi].kind == OBJ_PRIMARY_SELECTION_DEVICE && c->primary_device_count < 8)
            c->primary_device_ids[c->primary_device_count++] = c->objects[oi].id;
        // The host of before is gone, and the pointer with it.
        const WlConstraint *constraint = c->objects[oi].kind == OBJ_POINTER_CONSTRAINT ? c->objects[oi].data : NULL;
        if (constraint && constraint->active) pointer_unlocked(c, &c->objects[oi]);
    }
    return 0;
}

int wayland_compositor_snapshot_restore(WaylandCompositor *comp, SnapshotReader *in,
                                        const WaylandSnapshotOps *ops) {
    if (!comp || !in || !ops || !ops->restore_conn || !ops->restore_file) return -LINUX_EINVAL;
    for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
        if (comp->clients[i]) {
            client_destroy(comp->clients[i]);
            comp->clients[i] = NULL;
        }
    }

    memset(comp->selections, 0, sizeof(comp->selections));
    size_t client_slot = 0;
    uint16_t tag = 0;
    SnapshotReader val;
    int rc;
    while ((rc = snapshot_tlv_next(in, &tag, &val)) > 0) {
        if (tag == WL_TAG_COMP_HEADER) {
            comp->next_win_id = snapshot_get_u32(&val);
            comp->next_serial = snapshot_get_u32(&val);
            comp->next_server_id = snapshot_get_u32(&val);
            if (val.error) return val.error;
        } else if (tag == WL_TAG_CLIENT) {
            if (client_slot >= WL_MAX_CLIENTS) return -LINUX_ENOSPC;
            int cerr = restore_wl_client(comp, client_slot++, &val, ops);
            if (cerr) return cerr;
        } else if (tag == WL_TAG_SELECTION) {
            uint32_t which = snapshot_get_u32(&val), slot = snapshot_get_u32(&val);
            uint32_t source = snapshot_get_u32(&val), serial = snapshot_get_u32(&val);
            if (val.error) return val.error;
            if (which >= SELECTIONS || slot >= client_slot || !source_find(comp->clients[slot], source))
                return -LINUX_EINVAL;
            comp->selections[which] = (WlSelection){.owner = comp->clients[slot], .source = source, .serial = serial};
        } else {
            int uerr = snapshot_tlv_unknown(tag);
            if (uerr) return uerr;
        }
    }
    if (rc < 0) return rc;
    // No program's: then the clipboard is this host's, which is news to the client that has the keyboard already.
    if (!comp->selections[SELECTION_CLIPBOARD].owner) cb_clipboard_changed(comp);

    // Reconstruct host windows & present their latest frames.
    for (size_t ci = 0; ci < WL_MAX_CLIENTS; ++ci) {
        WlClient *c = comp->clients[ci];
        if (!c) continue;
        for (size_t oi = 0; oi < c->object_count; ++oi) {
            if (c->objects[oi].kind != OBJ_SURFACE || !c->objects[oi].data) continue;
            WlSurface *s = c->objects[oi].data;
            if (!s->has_window) continue;
            HostPopupPlacement popup = {0};
            if (s->is_popup && s->popup_parent_id) {
                WlSurface *parent = find_surface_by_id(c, s->popup_parent_id);
                if (parent && parent->has_window) {
                    popup = (HostPopupPlacement){
                        .parent_id = parent->win_id,
                        .x = s->popup_rect.x,
                        .y = s->popup_rect.y,
                    };
                }
            } else if (s->is_subsurface && s->parent_surface_id) {
                WlSurface *parent = find_surface_by_id(c, s->parent_surface_id);
                if (parent && parent->has_window) {
                    popup = (HostPopupPlacement){
                        .parent_id = parent->win_id,
                        .x = s->sub_x,
                        .y = s->sub_y,
                    };
                }
            }
            const char *title = s->title[0] ? s->title : "VMIA";
            int borderless = popup.parent_id || s->is_csd;
            if (comp->hal.win_create &&
                comp->hal.win_create(comp->hal.ctx, s->win_id, s->width, s->height,
                                     title, borderless, popup, s->host_policy) == 0) {
                report_wishes(c, s);
                if (s->fullscreen && comp->hal.win_set_fullscreen)
                    comp->hal.win_set_fullscreen(comp->hal.ctx, s->win_id, 1);
                if (s->maximized && comp->hal.win_set_maximized)
                    comp->hal.win_set_maximized(comp->hal.ctx, s->win_id, 1);
                if (s->is_subsurface && comp->hal.win_set_position)
                    comp->hal.win_set_position(comp->hal.ctx, s->win_id, s->sub_x, s->sub_y);
                if (s->last_gpu_res && s->last_w > 0 && s->last_h > 0 && comp->hal.win_present_gpu) {
                    comp->hal.win_present_gpu(comp->hal.ctx, s->win_id, s->last_gpu_res,
                                              s->last_w, s->last_h, s->last_scale ? s->last_scale : 1, s->last_alpha);
                } else if (s->last_pixels && s->last_w > 0 && s->last_h > 0 && comp->hal.win_present_argb) {
                    comp->hal.win_present_argb(comp->hal.ctx, s->win_id, s->last_pixels,
                                               s->last_w, s->last_h, s->last_stride, s->last_scale, s->last_alpha);
                } else if (comp->hal.win_present_gpu) {
                    // Fallback for GPU subsurfaces whose last_gpu_res was not explicitly saved:
                    // match an active dmabuf WlBuffer owned by the same client with the surface's size.
                    for (size_t bi = 0; bi < c->object_count; ++bi) {
                        WlObject *bo = &c->objects[bi];
                        if (bo->kind != OBJ_BUFFER || !bo->data) continue;
                        WlBuffer *b = bo->data;
                        if (!b->gpu_resource) continue;
                        if (b->width == s->width && b->height == s->height) {
                            int has_alpha = drm_format_has_alpha(b->format);
                            s->last_gpu_res = b->gpu_resource;
                            s->last_w = b->width;
                            s->last_h = b->height;
                            s->last_scale = s->buffer_scale > 0 ? s->buffer_scale : 1;
                            s->last_alpha = has_alpha;
                            comp->hal.win_present_gpu(comp->hal.ctx, s->win_id, b->gpu_resource,
                                                      b->width, b->height, s->last_scale, has_alpha);
                            break;
                        }
                    }
                }
            } else {
                s->has_window = 0;
            }
        }
    }
    return in->error ? in->error : 0;
}

static int null_hal_win_create(void *ctx, uint32_t win_id, int32_t w, int32_t h, const char *title,
                               int borderless, HostPopupPlacement popup,
                               HostWindowPolicy policy) {
    (void)ctx;
    (void)win_id;
    (void)w;
    (void)h;
    (void)title;
    (void)borderless;
    (void)popup;
    (void)policy;
    return 0;
}

static void null_hal_win_destroy(void *ctx, uint32_t win_id) {
    (void)ctx;
    (void)win_id;
}

static void null_hal_win_present_argb(void *ctx, uint32_t win_id, const void *pixels,
                                      int32_t w, int32_t h, int32_t stride, int32_t scale,
                                      int has_alpha) {
    (void)ctx;
    (void)win_id;
    (void)pixels;
    (void)w;
    (void)h;
    (void)stride;
    (void)scale;
    (void)has_alpha;
}

static void null_hal_get_screen_size(void *ctx, int32_t *w, int32_t *h) {
    (void)ctx;
    if (w) *w = 1280;
    if (h) *h = 720;
}

HostDisplayHal wayland_null_display_hal(void) {
    return (HostDisplayHal){
        .win_create = null_hal_win_create,
        .win_destroy = null_hal_win_destroy,
        .win_present_argb = null_hal_win_present_argb,
        .get_screen_size = null_hal_get_screen_size,
    };
}
