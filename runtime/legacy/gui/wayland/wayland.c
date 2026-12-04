#define _DARWIN_C_SOURCE
#define _POSIX_C_SOURCE 200809L

#include "wayland.h"

#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <math.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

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
    WL_EVENT_QUEUE = 512,
    WL_DATA_WRITES = 8,
    WL_CLIPBOARD_TIMEOUT_MS = 5000,
};

enum {
    GLOBAL_COMPOSITOR    = 1,
    GLOBAL_SHM           = 2,
    GLOBAL_XDG_WM_BASE   = 3,
    GLOBAL_SEAT          = 4,
    GLOBAL_SUBCOMP       = 6,
    GLOBAL_DATA_MGR      = 7,
    GLOBAL_DECORATION    = 8,
    GLOBAL_VIEWPORTER    = 9,
    GLOBAL_TEXT_INPUT_V3 = 10,
    GLOBAL_WINDOW_CONTROLS = 11,
    GLOBAL_XDG_DIALOG    = 12,
    GLOBAL_XDG_OUTPUT    = 13,
    GLOBAL_VMIA_IOSURFACE = 14,
    GLOBAL_VMIA_GPU_LIFECYCLE = 15,
    GLOBAL_POINTER_GESTURES = 16,
    FIRST_OUTPUT_GLOBAL  = 256,
};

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
    OBJ_VMIA_IOSURFACE,
    OBJ_VMIA_GPU_LIFECYCLE,
    OBJ_BUFFER,
    OBJ_XDG_WM_BASE,
    OBJ_XDG_POSITIONER,
    OBJ_XDG_SURFACE,
    OBJ_XDG_TOPLEVEL,
    OBJ_XDG_POPUP,
    OBJ_XDG_DIALOG_MGR,
    OBJ_XDG_DIALOG,
    OBJ_SEAT,
    OBJ_POINTER,
    OBJ_POINTER_GESTURES,
    OBJ_POINTER_SWIPE,
    OBJ_POINTER_PINCH,
    OBJ_KEYBOARD,
    OBJ_TOUCH,
    OBJ_OUTPUT,
    OBJ_XDG_OUTPUT_MGR,
    OBJ_XDG_OUTPUT,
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
    OBJ_TEXT_INPUT_MGR_V3,
    OBJ_TEXT_INPUT_V3,
    OBJ_WINDOW_CONTROLS_MGR,
    OBJ_WINDOW_CONTROLS,
} WlObjKind;

typedef struct WlClient WlClient;
typedef struct WlSurface WlSurface;

typedef struct {
    HostSurfaceRect rect;
    int add;
} WlRegionOp;

typedef struct {
    WlRegionOp *ops;
    size_t count;
    size_t capacity;
} WlRegion;

enum { DECORATION_CLIENT = 1, DECORATION_SERVER = 2 };

typedef struct WlDecorationConfigure {
    uint32_t serial, mode;
    struct WlDecorationConfigure *next;
} WlDecorationConfigure;

typedef struct {
    HostSurfaceRect anchor_rect;
    int32_t width, height;
    int32_t offset_x, offset_y;
    uint32_t anchor, gravity, adjustment;
    int reactive;
} WlPositioner;

typedef struct WlPopupConfigure {
    HostSurfaceRect geometry;
    uint32_t serial;
    struct WlPopupConfigure *next;
} WlPopupConfigure;

typedef struct {
    WlPositioner positioner;
    WlPopupConfigure *configures, *last_configure;
    HostSurfaceRect acked_geometry, geometry;
    uint32_t grab_serial;
    int grabbed, dismissed;
} WlPopup;

typedef struct {
    void *mapped;
    size_t size;
    int refcount;
} WlShmMapping;

typedef struct {
    int fd;
    WlShmMapping *mapping;
    int refcount;
} WlShmPool;

typedef struct {
    WlShmPool *pool;
    void *native_surface;
    void (*release_native_surface)(void *surface);
    int32_t offset;
    int32_t width;
    int32_t height;
    int32_t stride;
    uint32_t format; // 0 = ARGB8888, 1 = XRGB8888
    uint32_t obj_id;
    size_t readers;
    WlClient *owner;
} WlBuffer;

typedef struct WlFrameRead {
    WaylandCompositor *comp;
    WlBuffer *buffer;
    WlShmMapping *mapping;
    struct WlFrameRead *next;
} WlFrameRead;

enum { SUB_PENDING, SUB_COMMITTED, SUB_CURRENT, SUB_STATE_COUNT };

typedef struct {
    WlSurface *next;
    int32_t x, y;
    int below_parent;
} WlSubsurfacePlacement;

typedef struct {
    void *image;
    int32_t width, height;
    int has_alpha;
} WlSurfaceFrame;

typedef struct WlSubsurfaceCallback {
    struct WlSubsurfaceCallback *next;
    uint32_t id;
    int state;
} WlSubsurfaceCallback;

typedef struct {
    WlSurface *parent;
    uint32_t id;
    int synchronized, visible, cached_commit, cached_buffer, cached_input;
    int32_t scale, dst_w, dst_h;
    int32_t committed_scale, committed_dst_w, committed_dst_h;
    int32_t root_x, root_y;
    WlRegion *committed_input;
    WlSurfaceFrame frame, committed_frame;
    WlSubsurfacePlacement placement[SUB_STATE_COUNT];
    WlSubsurfaceCallback *callbacks;
    WlSubsurfaceCallback **callback_end;
} WlSubsurface;

typedef struct {
    HostSurfaceLayer *layers;
    size_t capacity, count, root_index;
} WlSubsurfaceScene;

typedef struct {
    int32_t sent_width, sent_height;
    uint32_t serial;
    uint32_t sent_ms;
    uint32_t resume_ms;
    uint32_t probe_serial;
    uint32_t probe_ms;
    uint32_t preview_quiet_ms;
    uint32_t target_ms;
    uint32_t pending_since_ms;
    uint64_t queued_us;
    int active;
    int pending_target;
    enum { RESIZE_READY, RESIZE_WAIT_PONG, RESIZE_WAIT_ACK, RESIZE_WAIT_COMMIT, RESIZE_WAIT_FRAME } phase;
} WlLiveResize;

struct WlSurface {
    uint32_t obj_id;
    uint32_t win_id;      // non-zero once host window is created
    int has_window;
    int is_xdg;
    int is_popup;
    int is_csd;
    int maximized;
    int fullscreen, fullscreen_on_map;
    uint32_t fullscreen_output;
    int is_subsurface;
    int is_cursor;
    int is_drag_icon;
    int xdg_configured;
    uint32_t parent_surface_id;
    WlSubsurface *subsurface;
    WlSurface *children[SUB_STATE_COUNT];
    int pending_children, committed_children, scene_dirty;
    int layout_deferred;
    WlSubsurfaceScene scene;
    uint32_t xdg_surface_id;
    uint32_t xdg_wm_base_id;
    uint32_t xdg_toplevel_id;
    uint32_t toplevel_parent_id;
    uint32_t dialog_id;
    int dialog_modal;
    uint32_t xdg_popup_id;
    WlPopup *popup;
    uint32_t pending_buffer_id;
    int32_t pending_attach_x, pending_attach_y;
    int has_pending_buffer;
    uint32_t pending_frame_cb;
    HostPointerCursor cursor_image;
    int cursor_frame_committed;
    uint32_t last_frame_ms;
    int32_t buffer_scale;
    int32_t vp_dst_w;
    int32_t vp_dst_h;
    int32_t width;
    int32_t height;
    WlLiveResize resize;
    uint64_t resize_trace_since_us;
    uint32_t acked_configure;
    uint32_t resize_final_serial;
    uint64_t resize_final_us;
    HostWindowSizeLimits size_limits;
    HostWindowSizeLimits pending_size_limits;
    HostSurfaceRect window_geometry;
    HostSurfaceRect pending_window_geometry;
    HostSurfaceRect pointer_extent;
    HostWindowLocation location;
    uint32_t *outputs;
    size_t output_count, output_capacity;
    int output_seeded;
    WlRegion *input_region;
    WlRegion *pending_input_region;
    int input_region_pending;
    uint32_t decoration_id;
    uint32_t decoration_requested;
    uint32_t decoration_sent;
    uint32_t decoration_acked;
    uint32_t decoration_mode;
    WlDecorationConfigure *decoration_configures;
    WlDecorationConfigure *last_decoration_configure;
    uint32_t controls_id;
    uint32_t controls_serial;
    int controls_offered;
    int controls_acked;
    int controls_active;
    char title[256];
};

typedef struct {
    uint32_t obj_id;
    char mimes[16][64];
    size_t mime_count;
    uint32_t actions;
    int actions_set, selected, drag_used;
} WlDataSource;

typedef struct {
    unsigned references;
    uint64_t host_files_revision;
    HostClipboardData data[HOST_CLIPBOARD_FORMAT_COUNT];
} WlClipboard;

typedef struct {
    uint64_t generation, drag_id;
    uint32_t device, enter_serial;
    uint32_t action;
    int accepted, finished;
    char *dropped_uris;
} WlDataOffer;

typedef struct {
    uint64_t id;
    WlClient *client;
    uint32_t window, device, surface, offer;
    int32_t last_x, last_y;
    int staging;
    char *uris;
} WlFileDrag;

typedef struct {
    uint64_t id;
    WlClient *client;
    uint32_t window, device, origin, source;
    uint32_t started;
    enum { EXPORT_READING, EXPORT_STARTING, EXPORT_DRAGGING, EXPORT_DROPPED } phase;
    int read_fd;
    char *uris;
    size_t length;
} WlFileExport;

typedef struct {
    int fd;
    int active;
    size_t capacity;
} WlClipboardRead;

typedef struct {
    WlClipboard *clipboard;
    WlClipboardRead reads[HOST_CLIPBOARD_FORMAT_COUNT];
    unsigned pending;
    size_t length;
    uint32_t last_read;
} WlClipboardImport;

typedef struct {
    WlClipboard *clipboard;
    const void *data;
    size_t length, offset;
    int fd;
    uint32_t last_write;
} WlDataWrite;

typedef struct {
    char text[HOST_TEXT_INPUT_MAX_BYTES + 1];
    uint32_t cursor, anchor;
    int present;
} WlSurroundingText;

typedef struct {
    uint32_t obj_id, commit_serial, focused_surface;
    uint64_t session, surrounding_revision;
    enum { TEXT_INPUT_KEEP, TEXT_INPUT_ENABLE, TEXT_INPUT_DISABLE } pending_mode;
    WlSurroundingText surrounding, pending_surrounding;
    char preedit[HOST_TEXT_INPUT_MAX_BYTES + 1];
    int32_t preedit_begin, preedit_end;
    HostSurfaceRect caret, pending_caret;
    int fresh_surrounding, pending_caret_set, pending_external_change;
    int sensitive, pending_sensitive, pending_content_type;
} WlTextInput;

typedef struct {
    uint32_t id;
    WlObjKind kind;
    uint32_t version;
    void *data;
    uint32_t aux_id; // e.g., surface_id for xdg_surface/xdg_toplevel/xdg_popup
    uint32_t related_id;
} WlObject;

typedef struct {
    uint32_t name;
    HostDisplayOutput display;
} WlOutput;

typedef struct {
    uint32_t serial, toplevel_id;
} WlInputSerial;

struct WlClient {
    WaylandCompositor *comp;
    int fd;
    int dead;
    uint8_t in_buf[WL_BUF_CAP];
    size_t in_len;
    int in_fds[WL_FD_QUEUE];
    size_t in_fd_head;
    size_t in_fd_count;
    uint8_t out_buf[WL_BUF_CAP];
    size_t out_len;
    struct {
        size_t offset;
        int fd;
    } out_fds[WL_FD_QUEUE];
    size_t out_fd_count;
    WlObject objects[WL_MAX_OBJECTS];
    size_t object_count;
    uint32_t gpu_lifecycle_id, gpu_ticket;
    uint32_t pointer_ids[8];
    size_t pointer_count;
    uint32_t keyboard_ids[8];
    size_t keyboard_count;
    uint32_t text_input_ids[8];
    size_t text_input_count;
    uint32_t data_device_ids[8];
    size_t data_device_count;
    uint32_t next_server_id;
    uint32_t pointer_focus_surface;
    uint32_t pointer_enter_serial;
    uint32_t pointer_left_serial;
    uint32_t cursor_surface_id;
    int32_t cursor_hotspot_x, cursor_hotspot_y;
    HostCursorKind cursor_kind;
    uint32_t pointer_buttons;
    int pointer_inside;
    uint32_t keyboard_focus_surface;
    WlInputSerial input_serials[16];
    size_t next_input_serial;
};

typedef enum {
    EV_POINTER_MOTION,
    EV_POINTER_BUTTON,
    EV_POINTER_AXIS,
    EV_POINTER_PINCH,
    EV_POINTER_LEAVE,
    EV_KEY,
    EV_IME_EDIT,
    EV_FILE_DRAG,
    EV_FILE_EXPORT,
    EV_FOCUS,
    EV_DEACTIVATE,
    EV_OUTPUTS_CHANGED,
    EV_WINDOW_LOCATION,
    EV_POPUP_WORK_AREA,
    EV_CONFIGURE,
    EV_FULLSCREEN,
    EV_CLOSE,
    EV_CLIPBOARD_CHANGED,
} HostEvKind;

typedef struct {
    HostEvKind kind;
    uint32_t win_id;
    double x, y;
    uint32_t u1, u2, u3, u4, time_ms;
    int32_t w, h;
    uint64_t queued_us;
    union {
        struct {
            uint64_t session, surrounding_revision;
            char *text;
        } ime;
        HostWindowLocation location;
        struct { uint64_t id; char *uris; } drag;
    };
} HostEvent;

typedef enum { GPU_EVENT_NONE, GPU_EVENT_PREPARE, GPU_EVENT_RESUME } GpuLifecycleEvent;

struct WaylandCompositor {
    char socket_path[256];
    int listen_fd;
    int wake_pipe[2];
    int stop;
    int trace_resize;
    HostResizeTrace resize_trace;
    HostDisplayHal hal;
    HostSurfaceRect window_controls_area;
    WlOutput *outputs;
    size_t output_count;
    uint32_t next_output_global;
    uint64_t output_revision;
    WlClient *clients[WL_MAX_CLIENTS];
    WlClient *pointer_client;
    uint32_t pointer_window;
    WlClient *keyboard_client;
    uint64_t next_text_input_session;
    uint32_t next_win_id;
    uint32_t next_serial;
    uint32_t next_server_id;
    int keymap_fd;
    uint32_t keymap_size;
    WlClipboard *clipboard;
    uint64_t clipboard_generation, host_clipboard_revision;
    WlClient *selection_client;
    uint32_t selection_source;
    WlClipboardImport clipboard_import;
    WlDataWrite data_writes[WL_DATA_WRITES];
    WlFileDrag file_drag;
    WlFileExport file_export;
    uint64_t next_file_export;

    pthread_mutex_t ev_lock;
    pthread_cond_t gpu_event_done;
    int gpu_lifecycle_enabled;
    GpuLifecycleEvent gpu_event;
    uint64_t gpu_generation;
    uint32_t gpu_ticket;
    unsigned gpu_awaiting;
    int gpu_result;
    WlFrameRead *completed_frames;
    HostEvent ev_queue[WL_EVENT_QUEUE];
    size_t ev_head;
    size_t ev_count;
};

// ============================================================================
// Helpers: time, alignment, keymap memfd
// ============================================================================

static uint64_t now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint32_t now_ms(void) {
    return (uint32_t)(now_us() / 1000u);
}

static void trace_resize_event(WaylandCompositor *comp, HostResizeStage stage,
                               uint64_t stamp, uint64_t started, uint32_t window,
                               uint32_t serial, uint32_t detail) {
    comp->resize_trace.emit(comp->resize_trace.ctx, (HostResizeEvent){
        .stage = stage, .stamp_us = stamp, .started_us = started,
        .window = window, .serial = serial, .detail = detail});
}

static size_t align4(size_t n) {
    return (n + 3u) & ~(size_t)3u;
}

static int32_t wl_fixed(double v) {
    return (int32_t)llround(v * 256.0);
}

static int create_keymap_fd(uint32_t *out_size) {
    char tmpl[] = "/tmp/vmia-xkb.XXXXXX";
    int fd = mkstemp(tmpl);
    if (fd < 0) return -1;
    unlink(tmpl);
    fcntl(fd, F_SETFD, FD_CLOEXEC);
    size_t len = sizeof(kUsQwertyKeymap); // includes trailing NUL as required by XKB_V1
    ssize_t wr = write(fd, kUsQwertyKeymap, len);
    if (wr != (ssize_t)len) { close(fd); return -1; }
    *out_size = (uint32_t)len;
    return fd;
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

static ssize_t send_wayland_fd(WlClient *c, size_t length) {
    struct iovec iov = {.iov_base = c->out_buf, .iov_len = length};
    union {
        struct cmsghdr align;
        char bytes[CMSG_SPACE(sizeof(int))];
    } control = {0};
    struct msghdr msg = {.msg_iov = &iov, .msg_iovlen = 1,
                         .msg_control = control.bytes, .msg_controllen = sizeof(control.bytes)};
    struct cmsghdr *cm = CMSG_FIRSTHDR(&msg);
    cm->cmsg_level = SOL_SOCKET;
    cm->cmsg_type = SCM_RIGHTS;
    cm->cmsg_len = CMSG_LEN(sizeof(int));
    memcpy(CMSG_DATA(cm), &c->out_fds[0].fd, sizeof(int));
    return sendmsg(c->fd, &msg, MSG_DONTWAIT | MSG_NOSIGNAL);
}

static void client_flush(WlClient *c) {
    while (c->out_len > 0 && !c->dead) {
        int send_fd = c->out_fd_count && c->out_fds[0].offset == 0;
        size_t length = c->out_len;
        if (c->out_fd_count > (size_t)send_fd) length = c->out_fds[send_fd].offset;
        ssize_t n = send_fd ? send_wayland_fd(c, length) : send(c->fd, c->out_buf, length, MSG_DONTWAIT | MSG_NOSIGNAL);
        if (n > 0) {
            if (send_fd) {
                close(c->out_fds[0].fd);
                --c->out_fd_count;
                memmove(c->out_fds, c->out_fds + 1, c->out_fd_count * sizeof(c->out_fds[0]));
            }
            for (size_t i = 0; i < c->out_fd_count; ++i) c->out_fds[i].offset -= (size_t)n;
            c->out_len -= (size_t)n;
            if (c->out_len) memmove(c->out_buf, c->out_buf + n, c->out_len);
        } else if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
            break;
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            c->dead = 1;
            break;
        }
    }
}

static int client_queue(WlClient *c, WlMsg *m, int fd) {
    if (c->dead) return -1;
    if (c->out_len + m->len > sizeof(c->out_buf) || (fd >= 0 && c->out_fd_count == WL_FD_QUEUE)) {
        client_flush(c);
        if (c->dead || c->out_len + m->len > sizeof(c->out_buf) || (fd >= 0 && c->out_fd_count == WL_FD_QUEUE)) {
            c->dead = 1;
            return -1;
        }
    }
    if (fd >= 0) {
        int copy = fcntl(fd, F_DUPFD_CLOEXEC, 0);
        if (copy < 0) return -1;
        c->out_fds[c->out_fd_count].offset = c->out_len;
        c->out_fds[c->out_fd_count++].fd = copy;
    }
    msg_finish(m);
    memcpy(c->out_buf + c->out_len, m->data, m->len);
    c->out_len += m->len;
    return 0;
}

static void client_send(WlClient *c, WlMsg *m) {
    client_queue(c, m, -1);
}

static int client_send_with_fd(WlClient *c, WlMsg *m, int fd) {
    return client_queue(c, m, fd);
}

// ============================================================================
// Object Table Management
// ============================================================================

static WlObject *obj_find(WlClient *c, uint32_t id) {
    for (size_t i = 0; i < c->object_count; ++i)
        if (c->objects[i].id == id) return &c->objects[i];
    return NULL;
}

static WlObject *obj_add(WlClient *c, uint32_t id, WlObjKind kind, uint32_t version, void *data) {
    if (!id) return NULL;
    WlObject *existing = obj_find(c, id);
    if (existing) {
        existing->kind = kind;
        existing->version = version;
        existing->data = data;
        existing->aux_id = 0;
        existing->related_id = 0;
        return existing;
    }
    if (c->object_count >= WL_MAX_OBJECTS) return NULL;
    WlObject *o = &c->objects[c->object_count++];
    *o = (WlObject){.id = id, .kind = kind, .version = version, .data = data};
    return o;
}

static WlShmMapping *shm_mapping_create(int fd, size_t size) {
    WlShmMapping *mapping = malloc(sizeof(*mapping));
    if (!mapping) return NULL;
    void *pixels = mmap(NULL, size, PROT_READ, MAP_SHARED, fd, 0);
    if (pixels == MAP_FAILED) { free(mapping); return NULL; }
    *mapping = (WlShmMapping){.mapped = pixels, .size = size, .refcount = 1};
    return mapping;
}

static void shm_mapping_unref(WlShmMapping *mapping) {
    if (!mapping || --mapping->refcount) return;
    munmap(mapping->mapped, mapping->size);
    free(mapping);
}

static void shm_pool_unref(WlShmPool *p) {
    if (!p) return;
    if (--p->refcount > 0) return;
    shm_mapping_unref(p->mapping);
    if (p->fd >= 0) close(p->fd);
    free(p);
}

static void free_buffer(WlBuffer *buffer) {
    shm_pool_unref(buffer->pool);
    if (buffer->native_surface) buffer->release_native_surface(buffer->native_surface);
    free(buffer);
}

static void region_destroy(WlRegion *region) {
    if (!region) return;
    free(region->ops);
    free(region);
}

static WlRegion *region_snapshot(const WlRegion *source) {
    WlRegion *copy = calloc(1, sizeof(*copy));
    if (!copy || !source->count) return copy;
    copy->ops = malloc(source->count * sizeof(*copy->ops));
    if (!copy->ops) { free(copy); return NULL; }
    memcpy(copy->ops, source->ops, source->count * sizeof(*copy->ops));
    copy->capacity = copy->count = source->count;
    return copy;
}

static int region_append(WlRegion *region, WlRegionOp op) {
    if (region->count == region->capacity) {
        if (region->capacity > SIZE_MAX / sizeof(*region->ops) / 2) return -1;
        size_t capacity = region->capacity ? region->capacity * 2 : 8;
        WlRegionOp *ops = realloc(region->ops, capacity * sizeof(*ops));
        if (!ops) return -1;
        region->ops = ops;
        region->capacity = capacity;
    }
    region->ops[region->count++] = op;
    return 0;
}

static int rect_contains(HostSurfaceRect rect, double x, double y) {
    return x >= rect.x && y >= rect.y &&
           x < (int64_t)rect.x + rect.width && y < (int64_t)rect.y + rect.height;
}

static int surface_accepts_pointer(const WlSurface *s, double x, double y) {
    if (!rect_contains(s->pointer_extent, x, y)) return 0;
    if (!s->input_region) return 1;
    // The last operation covering a point decides whether it belongs to the region.
    for (size_t i = s->input_region->count; i > 0; --i) {
        const WlRegionOp *op = &s->input_region->ops[i - 1];
        if (rect_contains(op->rect, x, y)) return op->add;
    }
    return 0;
}

static int surface_has_input(const WlSurface *s) {
    if (!s->input_region) return 1;
    for (size_t i = 0; i < s->input_region->count; ++i)
        if (s->input_region->ops[i].add) return 1;
    return 0;
}

static void ack_decoration(WlSurface *s, uint32_t serial) {
    while (s->decoration_configures && (int32_t)(serial - s->decoration_configures->serial) >= 0) {
        WlDecorationConfigure *configure = s->decoration_configures;
        s->decoration_acked = configure->mode;
        s->decoration_configures = configure->next;
        free(configure);
    }
    if (!s->decoration_configures) s->last_decoration_configure = NULL;
}

static void clear_decoration_configures(WlSurface *s) {
    while (s->decoration_configures) {
        WlDecorationConfigure *configure = s->decoration_configures;
        s->decoration_configures = configure->next;
        free(configure);
    }
    s->last_decoration_configure = NULL;
}

static void free_popup(WlPopup *popup) {
    if (!popup) return;
    while (popup->configures) {
        WlPopupConfigure *configure = popup->configures;
        popup->configures = configure->next;
        free(configure);
    }
    free(popup);
}

static void dismiss_child_popups(WlClient *c, uint32_t parent_id);
static void pointer_leave(WlClient *c);
static void surface_keyboard_focus(WlClient *c, WlSurface *s, int focused);
static void reset_text_input(WlClient *c, WlTextInput *ti);
static void destroy_subsurface(WlClient *c, WlSurface *s);
static void orphan_subsurfaces(WlClient *c, WlSurface *s);
static void hide_subsurface_tree(WlClient *c, WlSurface *s);
static void detach_toplevel(WlClient *c, WlSurface *s);
static void clear_surface_outputs(WlClient *c, WlSurface *s);
static void publish_pointer_cursor(WlClient *c);
static void clipboard_source_destroyed(WlClient *c, uint32_t id);
static void release_file_drag_resource(WlClient *c, WlObjKind kind, uint32_t id);
static void cancel_file_drag(WaylandCompositor *comp);
static void finish_file_export(WaylandCompositor *comp, int copied, int cancel_native);
static void release_file_export_resource(WlClient *c, WlObjKind kind, uint32_t id);

static void end_pointer_pinch(WlClient *c, uint32_t pointer, uint32_t time, int cancelled) {
    uint32_t serial = c->comp->next_serial + 1;
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *gesture = &c->objects[i];
        if (gesture->kind != OBJ_POINTER_PINCH || !gesture->aux_id ||
            (pointer && gesture->related_id != pointer)) continue;
        gesture->aux_id = 0;
        c->comp->next_serial = serial;
        WlMsg m;
        msg_begin(&m, gesture->id, 2); // zwp_pointer_gesture_pinch_v1.end
        msg_u32(&m, serial);
        msg_u32(&m, time);
        msg_i32(&m, cancelled);
        client_send(c, &m);
    }
}

static void obj_destroy_data(WlClient *c, WlObject *o) {
    if (!o) return;
    if (o->kind == OBJ_SHM_POOL) {
        shm_pool_unref(o->data);
    } else if (o->kind == OBJ_BUFFER) {
        WlBuffer *b = o->data;
        if (b) {
            b->owner = NULL;
            if (!b->readers) free_buffer(b);
        }
    } else if (o->kind == OBJ_SURFACE) {
        WlSurface *s = o->data;
        if (s) {
            if (!c->dead) dismiss_child_popups(c, s->obj_id);
            if (!c->dead && s->xdg_toplevel_id) detach_toplevel(c, s);
            if (s->subsurface) {
                WlObject *role = obj_find(c, s->subsurface->id);
                if (role && role->kind == OBJ_SUBSURFACE) role->aux_id = 0;
                destroy_subsurface(c, s);
            }
            orphan_subsurfaces(c, s);
            release_file_drag_resource(c, OBJ_SURFACE, s->obj_id);
            release_file_export_resource(c, OBJ_SURFACE, s->obj_id);
            if (s->has_window && c->comp->file_export.window == s->win_id) finish_file_export(c->comp, 0, 1);
            if (c->comp->file_drag.window == s->win_id && s->has_window) cancel_file_drag(c->comp);
            if (c->keyboard_focus_surface == s->obj_id) surface_keyboard_focus(c, s, 0);
            if (s->has_window && c->comp->hal.win_destroy)
                c->comp->hal.win_destroy(c->comp->hal.ctx, s->win_id);
            if (c->pointer_focus_surface == s->obj_id) {
                pointer_leave(c);
                c->pointer_buttons = 0;
            }
            if (c->cursor_surface_id == s->obj_id) {
                c->cursor_surface_id = 0;
                c->cursor_kind = HOST_CURSOR_DEFAULT;
                publish_pointer_cursor(c);
            }
            region_destroy(s->input_region);
            region_destroy(s->pending_input_region);
            clear_decoration_configures(s);
            free_popup(s->popup);
            free(s->outputs);
            free((void *)s->cursor_image.pixels);
            free(s->scene.layers);
            free(s);
        }
    } else if (o->kind == OBJ_XDG_POSITIONER) {
        free(o->data);
    } else if (o->kind == OBJ_REGION) {
        region_destroy(o->data);
    } else if (o->kind == OBJ_POINTER) {
        end_pointer_pinch(c, o->id, now_ms(), 1);
        for (size_t i = 0; i < c->object_count; ++i) {
            WlObject *gesture = &c->objects[i];
            if ((gesture->kind == OBJ_POINTER_PINCH || gesture->kind == OBJ_POINTER_SWIPE) &&
                gesture->related_id == o->id) gesture->related_id = 0;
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
        if (o->data) reset_text_input(c, o->data);
        for (size_t i = 0; i < c->text_input_count; ++i)
            if (c->text_input_ids[i] == o->id) {
                c->text_input_ids[i] = c->text_input_ids[--c->text_input_count];
                break;
            }
        free(o->data);
    } else if (o->kind == OBJ_DATA_DEVICE) {
        release_file_drag_resource(c, OBJ_DATA_DEVICE, o->id);
        release_file_export_resource(c, OBJ_DATA_DEVICE, o->id);
        for (size_t i = 0; i < c->data_device_count; ++i)
            if (c->data_device_ids[i] == o->id) {
                c->data_device_ids[i] = c->data_device_ids[--c->data_device_count];
                break;
            }
    } else if (o->kind == OBJ_DATA_SOURCE) {
        clipboard_source_destroyed(c, o->id);
        release_file_export_resource(c, OBJ_DATA_SOURCE, o->id);
        free(o->data);
    } else if (o->kind == OBJ_DATA_OFFER) {
        release_file_drag_resource(c, OBJ_DATA_OFFER, o->id);
        WlDataOffer *offer = o->data;
        if (offer) free(offer->dropped_uris);
        free(offer);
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
            WlObject removed = c->objects[i];
            c->objects[i] = c->objects[--c->object_count];
            obj_destroy_data(c, &removed);
            if (notify_client && id < 0xff000000u) send_delete_id(c, id);
            return;
        }
    }
}

static int client_pop_fd(WlClient *c) {
    if (c->in_fd_count == 0) return -1;
    int fd = c->in_fds[c->in_fd_head];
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

static uint32_t send_xdg_configure(WlClient *c, WlSurface *s, int32_t width, int32_t height,
                                   int activated, int maximized, int resizing) {
    uint32_t serial = ++c->comp->next_serial;
    if (s->decoration_id && s->decoration_requested != s->decoration_sent) {
        WlDecorationConfigure *configure = malloc(sizeof(*configure));
        if (!configure) { c->dead = 1; return serial; }
        *configure = (WlDecorationConfigure){.serial = serial, .mode = s->decoration_requested};
        if (s->last_decoration_configure)
            s->last_decoration_configure->next = configure;
        else
            s->decoration_configures = configure;
        s->last_decoration_configure = configure;
        s->decoration_sent = configure->mode;
        WlMsg m;
        msg_begin(&m, s->decoration_id, 0); // zxdg_toplevel_decoration_v1.configure
        msg_u32(&m, configure->mode);
        client_send(c, &m);
    }
    if (s->xdg_toplevel_id) {
        WlMsg m;
        msg_begin(&m, s->xdg_toplevel_id, 0); // xdg_toplevel.configure
        msg_i32(&m, width);
        msg_i32(&m, height);
        uint32_t states[3];
        size_t sc = 0;
        if (s->fullscreen) states[sc++] = 2; // XDG_TOPLEVEL_STATE_FULLSCREEN = 2
        else {
            if (maximized) states[sc++] = 1; // XDG_TOPLEVEL_STATE_MAXIMIZED = 1
            if (resizing)  states[sc++] = 3; // XDG_TOPLEVEL_STATE_RESIZING = 3
        }
        if (activated) states[sc++] = 4; // XDG_TOPLEVEL_STATE_ACTIVATED = 4
        msg_array(&m, states, sc * sizeof(uint32_t));
        client_send(c, &m);
    }
    if (s->xdg_surface_id) {
        WlMsg m;
        msg_begin(&m, s->xdg_surface_id, 0); // xdg_surface.configure
        msg_u32(&m, serial);
        client_send(c, &m);
    }
    s->xdg_configured = 1;
    return serial;
}

static uint32_t send_host_resize(WlClient *c, WlSurface *s, int live, uint64_t queued_us) {
    uint32_t serial = send_xdg_configure(c, s, s->width, s->height, 1, s->maximized, live);
    if (!live && queued_us) {
        s->resize_final_serial = serial;
        s->resize_final_us = queued_us;
    }
    if ((c->comp->trace_resize || c->comp->resize_trace.emit) && queued_us && s->xdg_toplevel_id) {
        s->resize_trace_since_us = now_us();
        if (c->comp->resize_trace.emit)
            c->comp->resize_trace.emit(c->comp->resize_trace.ctx, (HostResizeEvent){
                .stamp_us = s->resize_trace_since_us, .started_us = queued_us, .window = s->win_id,
                .serial = serial, .detail = (uint32_t)live, .stage = HOST_RESIZE_CONFIGURE});
    }
    if (c->comp->trace_resize && queued_us && s->xdg_toplevel_id) {
        fprintf(stderr, "resize_trace stage=configure window=%u serial=%u live=%d width=%d height=%d "
                        "supersedes=%u queued_us=%" PRIu64 " stamp_us=%" PRIu64 "\n",
                s->win_id, serial, live, s->width, s->height,
                !live && s->resize.phase >= RESIZE_WAIT_ACK ? s->resize.serial : 0, queued_us,
                s->resize_trace_since_us);
    }
    return serial;
}

static uint64_t resize_trace_stamp(const WlSurface *s) {
    if (!s->resize_trace_since_us) return 0;
    uint64_t stamp = now_us();
    // Include late frames after release without continuously tracing a steady window.
    return stamp - s->resize_trace_since_us < 5000000u ? stamp : 0;
}

static int newer_resize_event_pending(WaylandCompositor *comp, uint32_t win_id) {
    int pending = 0;
    pthread_mutex_lock(&comp->ev_lock);
    for (size_t i = 0; i < comp->ev_count; ++i) {
        const HostEvent *ev = &comp->ev_queue[(comp->ev_head + i) % WL_EVENT_QUEUE];
        if (ev->kind == EV_CONFIGURE && ev->win_id == win_id) {
            pending = 1;
            break;
        }
    }
    pthread_mutex_unlock(&comp->ev_lock);
    return pending;
}

// Change the window as frames arrive, with at most one live configure in flight.
// Once the client catches up, send the current target even if the pointer is moving.
static int flush_live_resize(WlClient *c, WlSurface *s, uint32_t now) {
    const uint32_t min_frame_interval_ms = 16;
    WlLiveResize *resize = &s->resize;
    if (!resize->active || resize->phase != RESIZE_READY) return -1;
    if (resize->sent_width == s->width && resize->sent_height == s->height) {
        resize->probe_serial = 0;
        resize->pending_target = 0;
        return -1;
    }
    uint32_t elapsed = now - resize->sent_ms;
    if (resize->serial && elapsed < min_frame_interval_ms)
        return (int)(min_frame_interval_ms - elapsed);
    if ((resize->serial || resize->probe_serial) && (int32_t)(resize->resume_ms - now) > 0)
        return (int)(resize->resume_ms - now);
    if (newer_resize_event_pending(c->comp, s->win_id)) return -1;
    if (!resize->probe_serial && s->xdg_wm_base_id) {
        // Keep changing geometry local until the client can dispatch shell events.
        // A ping cannot make it lay out an already stale size.
        resize->probe_serial = ++c->comp->next_serial;
        resize->probe_ms = resize->resume_ms = now;
        resize->phase = RESIZE_WAIT_PONG;
        WlMsg ping;
        msg_begin(&ping, s->xdg_wm_base_id, 0);
        msg_u32(&ping, resize->probe_serial);
        client_send(c, &ping);
        if (c->comp->trace_resize)
            fprintf(stderr, "resize_trace stage=probe window=%u serial=%u stamp_us=%" PRIu64 "\n",
                    s->win_id, resize->probe_serial, now_us());
        return 0;
    }
    // A slow frame makes each preview expensive. Let recent changes settle
    // after the readiness ping, with a deadline so continuous motion still
    // produces live frames. The final configure bypasses this gate.
    if (resize->pending_target && resize->preview_quiet_ms) {
        uint32_t quiet = now - resize->target_ms;
        uint32_t age = now - resize->pending_since_ms;
        uint32_t limit = resize->preview_quiet_ms + min_frame_interval_ms;
        if (quiet < resize->preview_quiet_ms && age < limit) {
            uint32_t until_quiet = resize->preview_quiet_ms - quiet;
            uint32_t until_limit = limit - age;
            return (int)(until_quiet < until_limit ? until_quiet : until_limit);
        }
    }
    resize->probe_serial = 0;
    resize->pending_target = 0;
    resize->sent_width = s->width;
    resize->sent_height = s->height;
    resize->sent_ms = now;
    resize->serial = send_host_resize(c, s, 1, resize->queued_us);
    resize->phase = RESIZE_WAIT_ACK;
    return 0;
}

static void live_resize_frame_ready(WlLiveResize *resize, uint32_t now) {
    // Slow clients benefit from a short gap to absorb more pointer events and
    // finish work from the frame they just submitted. Mouse-up bypasses this gap.
    uint32_t elapsed = now - resize->sent_ms;
    uint32_t pause = elapsed > 32 ? elapsed / 4 : 0;
    resize->resume_ms = now + (pause < 32 ? pause : 32);
    uint32_t quiet = elapsed > 48 ? elapsed / 2 : 0;
    resize->preview_quiet_ms = quiet < 32 ? quiet : 32;
    if (resize->pending_target) resize->pending_since_ms = now;
    resize->phase = RESIZE_READY;
}

static void resize_probe_pong(WlClient *c, uint32_t base, uint32_t serial, uint32_t now) {
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *o = &c->objects[i];
        WlSurface *s = o->kind == OBJ_SURFACE ? o->data : NULL;
        if (!s || s->xdg_wm_base_id != base || s->resize.phase != RESIZE_WAIT_PONG ||
            s->resize.probe_serial != serial) continue;
        uint32_t delay = now - s->resize.probe_ms;
        // After a stall, coalesce the pointer events that were already in flight.
        s->resize.resume_ms = now + (delay > 32 ? 16 : 0);
        s->resize.phase = RESIZE_READY;
        if (c->comp->trace_resize)
            fprintf(stderr, "resize_trace stage=pong window=%u serial=%u delay_ms=%u stamp_us=%" PRIu64 "\n",
                    s->win_id, serial, delay, now_us());
        break;
    }
}

static int awaiting_final_resize(const WlSurface *s) {
    return s->resize_final_us && !s->resize.active &&
           (int32_t)(s->acked_configure - s->resize_final_serial) < 0;
}

static int wl_debug_enabled(void) {
    static int cached = -1;
    if (cached < 0) {
        const char *e = getenv("VMIA_WL_DEBUG");
        cached = (e && strcmp(e, "1") == 0) ? 1 : 0;
    }
    return cached;
}

static void send_output_global(WlClient *c, uint32_t registry, const WlOutput *output) {
    WlMsg event;
    msg_begin(&event, registry, 0); // wl_registry.global
    msg_u32(&event, output->name);
    msg_str(&event, "wl_output");
    msg_u32(&event, 4);
    client_send(c, &event);
}

static void complete_gpu_prepare(WlClient *c, uint32_t ticket, int success) {
    if (!ticket || ticket != c->gpu_ticket) return;
    c->gpu_ticket = 0;
    WaylandCompositor *comp = c->comp;
    pthread_mutex_lock(&comp->ev_lock);
    if (comp->gpu_result == EINPROGRESS && comp->gpu_ticket == ticket) {
        if (!success) comp->gpu_result = ECANCELED;
        else if (!--comp->gpu_awaiting) comp->gpu_result = 0;
        if (comp->gpu_result != EINPROGRESS) pthread_cond_signal(&comp->gpu_event_done);
    }
    pthread_mutex_unlock(&comp->ev_lock);
}

static void dispatch_gpu_event(WaylandCompositor *comp) {
    pthread_mutex_lock(&comp->ev_lock);
    GpuLifecycleEvent event = comp->gpu_event;
    if (event == GPU_EVENT_NONE) { pthread_mutex_unlock(&comp->ev_lock); return; }
    comp->gpu_event = GPU_EVENT_NONE;
    comp->gpu_awaiting = 0;
    for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
        WlClient *c = comp->clients[i];
        if (!c || c->dead || !c->gpu_lifecycle_id) continue;
        WlMsg message;
        msg_begin(&message, c->gpu_lifecycle_id, event == GPU_EVENT_PREPARE ? 0 : 1);
        if (event == GPU_EVENT_PREPARE) {
            c->gpu_ticket = comp->gpu_ticket;
            ++comp->gpu_awaiting;
            msg_u32(&message, c->gpu_ticket);
        } else {
            c->gpu_ticket = 0;
            msg_u32(&message, (uint32_t)(comp->gpu_generation >> 32));
            msg_u32(&message, (uint32_t)comp->gpu_generation);
        }
        client_send(c, &message);
        client_flush(c);
    }
    if (!comp->gpu_awaiting) {
        comp->gpu_result = 0;
        pthread_cond_signal(&comp->gpu_event_done);
    }
    pthread_mutex_unlock(&comp->ev_lock);
}

static void send_registry_globals(WlClient *c, uint32_t reg_id) {
    static const struct { uint32_t name; const char *iface; uint32_t ver; } globals[] = {
        {GLOBAL_COMPOSITOR,    "wl_compositor",                 4},
        {GLOBAL_SHM,           "wl_shm",                        1},
        {GLOBAL_XDG_WM_BASE,   "xdg_wm_base",                   3},
        {GLOBAL_SEAT,          "wl_seat",                       5},
        {GLOBAL_POINTER_GESTURES, "zwp_pointer_gestures_v1",    1},
        {GLOBAL_SUBCOMP,       "wl_subcompositor",              1},
        {GLOBAL_DATA_MGR,      "wl_data_device_manager",        3},
        {GLOBAL_DECORATION,    "zxdg_decoration_manager_v1",    1},
        {GLOBAL_VIEWPORTER,    "wp_viewporter",                 1},
        {GLOBAL_TEXT_INPUT_V3, "zwp_text_input_manager_v3",     1},
        {GLOBAL_WINDOW_CONTROLS, "vmia_toplevel_controls_manager_v1", 1},
        {GLOBAL_XDG_DIALOG,   "xdg_wm_dialog_v1",               1},
        {GLOBAL_XDG_OUTPUT,   "zxdg_output_manager_v1",         3},
        {GLOBAL_VMIA_IOSURFACE,"vmia_iosurface_v1",              1},
        {GLOBAL_VMIA_GPU_LIFECYCLE, "vmia_gpu_lifecycle_v1",     1},
    };
    for (size_t i = 0; i < sizeof(globals) / sizeof(globals[0]); ++i) {
        if (globals[i].name == GLOBAL_WINDOW_CONTROLS && !c->comp->window_controls_area.width)
            continue;
        if (globals[i].name == GLOBAL_XDG_DIALOG && !c->comp->hal.win_set_parent) continue;
        if (globals[i].name == GLOBAL_VMIA_IOSURFACE && !c->comp->hal.take_native_surface) continue;
        if (globals[i].name == GLOBAL_VMIA_GPU_LIFECYCLE && !c->comp->gpu_lifecycle_enabled) continue;
        WlMsg m;
        msg_begin(&m, reg_id, 0); // wl_registry.global
        msg_u32(&m, globals[i].name);
        msg_str(&m, globals[i].iface);
        msg_u32(&m, globals[i].ver);
        client_send(c, &m);
    }
    for (size_t i = 0; i < c->comp->output_count; ++i) send_output_global(c, reg_id, &c->comp->outputs[i]);
}

// ============================================================================
// Surface Commit -> Present to HostDisplayHal
// ============================================================================

static WlSurface *surface_root(WlSurface *s) {
    while (s && s->is_subsurface) s = s->subsurface ? s->subsurface->parent : NULL;
    return s;
}

static WlSurface *find_surface(WlClient *c, uint32_t id) {
    WlObject *o = obj_find(c, id);
    return o && o->kind == OBJ_SURFACE ? o->data : NULL;
}

static WlSurface *find_toplevel(WlClient *c, uint32_t id) {
    WlObject *o = obj_find(c, id);
    WlSurface *s = o && o->kind == OBJ_XDG_TOPLEVEL ? find_surface(c, o->aux_id) : NULL;
    return s && s->xdg_toplevel_id == id ? s : NULL;
}

static HostWindowRelation toplevel_relation(WlClient *c, WlSurface *s) {
    WlSurface *parent = find_surface(c, s->toplevel_parent_id);
    if (parent && parent->has_window) return (HostWindowRelation){parent->win_id, s->dialog_modal};
    return (HostWindowRelation){0};
}

static void release_modal_pointer(WlClient *c, WlSurface *s) {
    if (!s->dialog_modal || !s->toplevel_parent_id || !c->pointer_focus_surface) return;
    WlSurface *focus = surface_root(find_surface(c, c->pointer_focus_surface));
    while (focus && focus->popup) focus = find_surface(c, focus->parent_surface_id);
    for (WlSurface *parent = find_surface(c, s->toplevel_parent_id); parent;
         parent = find_surface(c, parent->toplevel_parent_id)) {
        if (parent != focus) continue;
        pointer_leave(c);
        c->pointer_buttons = 0;
        return;
    }
}

static void update_toplevel_parent(WlClient *c, WlSurface *s) {
    HostDisplayHal *hal = &c->comp->hal;
    if (s->has_window && hal->win_set_parent) {
        release_modal_pointer(c, s);
        hal->win_set_parent(hal->ctx, s->win_id, toplevel_relation(c, s));
    }
}

static void detach_toplevel(WlClient *c, WlSurface *s) {
    // An unmapped toplevel hands its children to its mapped parent, if any.
    WlSurface *parent = find_surface(c, s->toplevel_parent_id);
    uint32_t replacement = parent && parent->has_window ? parent->obj_id : 0;
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *o = &c->objects[i];
        WlSurface *child = o->kind == OBJ_SURFACE ? o->data : NULL;
        if (child && child->toplevel_parent_id == s->obj_id) {
            child->toplevel_parent_id = replacement;
            update_toplevel_parent(c, child);
        }
    }
    s->toplevel_parent_id = 0;
}

static void xdg_error(WlClient *c, uint32_t object, uint32_t code, const char *message) {
    WlMsg error;
    msg_begin(&error, 1, 0); // wl_display.error
    msg_u32(&error, object);
    msg_u32(&error, code);
    msg_str(&error, message);
    client_send(c, &error);
    client_flush(c);
    c->dead = 1;
}

static const WlPositioner *find_positioner(WlClient *c, uint32_t id) {
    WlObject *o = obj_find(c, id);
    const WlPositioner *p = o && o->kind == OBJ_XDG_POSITIONER ? o->data : NULL;
    if (!p || p->width <= 0 || p->height <= 0 || (!p->anchor_rect.width && !p->anchor_rect.height))
        return NULL;
    return p;
}

static int32_t surface_coordinate(int64_t value) {
    if (value < INT32_MIN) return INT32_MIN;
    if (value > INT32_MAX) return INT32_MAX;
    return (int32_t)value;
}

static int32_t position_popup_axis(int32_t start, int32_t span, int32_t *size,
                                  int anchor, int gravity, int32_t offset,
                                  int32_t minimum, int32_t available, uint32_t adjustment) {
    enum { SLIDE = 1, FLIP = 4, RESIZE = 16 };
    int64_t position = (int64_t)start + (int64_t)span * (anchor + 1) / 2
                     - (int64_t)*size * (1 - gravity) / 2 + offset;
    int64_t maximum = (int64_t)minimum + available;
    if (available <= 0 || (position >= minimum && position + *size <= maximum))
        return surface_coordinate(position);

    if (adjustment & FLIP) {
        int64_t flipped = (int64_t)start + (int64_t)span * (1 - anchor) / 2
                        - (int64_t)*size * (1 + gravity) / 2 + offset;
        if (flipped >= minimum && flipped + *size <= maximum) return surface_coordinate(flipped);
    }
    if (adjustment & SLIDE) {
        if (*size <= available && position + *size > maximum) position = maximum - *size;
        if (position < minimum || *size > available) position = minimum;
    }
    if (adjustment & RESIZE) {
        int64_t end = position + *size;
        int64_t visible_start = position < minimum ? minimum : position;
        int64_t visible_end = end > maximum ? maximum : end;
        if (visible_end > visible_start) {
            position = visible_start;
            *size = (int32_t)(visible_end - visible_start);
        }
    }
    return surface_coordinate(position);
}

static HostSurfaceRect position_popup(WlPositioner p, HostSurfaceRect area) {
    // Direction values shared by xdg_positioner.anchor and .gravity.
    static const int8_t horizontal[] = {0, 0, 0, -1, 1, -1, -1, 1, 1};
    static const int8_t vertical[] = {0, -1, 1, 0, 0, -1, 1, -1, 1};
    HostSurfaceRect rect = {.width = p.width, .height = p.height};
    rect.x = position_popup_axis(p.anchor_rect.x, p.anchor_rect.width, &rect.width,
                                 horizontal[p.anchor], horizontal[p.gravity], p.offset_x,
                                 area.x, area.width, p.adjustment);
    rect.y = position_popup_axis(p.anchor_rect.y, p.anchor_rect.height, &rect.height,
                                 vertical[p.anchor], vertical[p.gravity], p.offset_y,
                                 area.y, area.height, p.adjustment >> 1);
    return rect;
}

static void configure_popup(WlClient *c, WlSurface *s, const uint32_t *token) {
    WlPopup *popup = s->popup;
    WlSurface *parent = find_surface(c, s->parent_surface_id);
    if (!parent || !parent->has_window || popup->dismissed) return;
    HostSurfaceRect area = {0};
    if (c->comp->hal.win_popup_work_area)
        area = c->comp->hal.win_popup_work_area(c->comp->hal.ctx, parent->win_id);
    HostSurfaceRect rect = position_popup(popup->positioner, area);
    HostSurfaceRect previous = popup->last_configure ? popup->last_configure->geometry
                            : (popup->acked_geometry.width ? popup->acked_geometry : popup->geometry);
    if (s->xdg_configured && !token && memcmp(&rect, &previous, sizeof(rect)) == 0) return;

    WlPopupConfigure *configure = malloc(sizeof(*configure));
    if (!configure) { c->dead = 1; return; }
    WlMsg m;
    if (token) {
        msg_begin(&m, s->xdg_popup_id, 2); // xdg_popup.repositioned
        msg_u32(&m, *token);
        client_send(c, &m);
    }
    msg_begin(&m, s->xdg_popup_id, 0); // xdg_popup.configure
    msg_i32(&m, rect.x);
    msg_i32(&m, rect.y);
    msg_i32(&m, rect.width);
    msg_i32(&m, rect.height);
    client_send(c, &m);
    *configure = (WlPopupConfigure){.geometry = rect,
                                  .serial = send_xdg_configure(c, s, 0, 0, 0, 0, 0)};
    if (popup->last_configure) popup->last_configure->next = configure;
    else popup->configures = configure;
    popup->last_configure = configure;
}

static int ack_popup(WlPopup *popup, uint32_t serial) {
    WlPopupConfigure *match = popup->configures;
    while (match && match->serial != serial) match = match->next;
    if (!match) return 0;
    while (popup->configures) {
        WlPopupConfigure *configure = popup->configures;
        popup->acked_geometry = configure->geometry;
        popup->configures = configure->next;
        int done = configure == match;
        free(configure);
        if (done) break;
    }
    if (!popup->configures) popup->last_configure = NULL;
    return 1;
}

static void unmap_window(WlClient *c, WlSurface *s) {
    if (!s->has_window) return;
    if (c->comp->file_drag.window == s->win_id) cancel_file_drag(c->comp);
    if (c->comp->file_export.window == s->win_id) finish_file_export(c->comp, 0, 1);
    if (s->xdg_toplevel_id) detach_toplevel(c, s);
    hide_subsurface_tree(c, s);
    clear_surface_outputs(c, s);
    s->location = (HostWindowLocation){0};
    s->output_seeded = 0;
    s->scene_dirty |= s->children[SUB_CURRENT] != NULL;
    if (c->pointer_focus_surface == s->obj_id) {
        pointer_leave(c);
        c->pointer_buttons = 0;
    }
    if (c->keyboard_focus_surface == s->obj_id) surface_keyboard_focus(c, s, 0);
    if (c->comp->hal.win_destroy) c->comp->hal.win_destroy(c->comp->hal.ctx, s->win_id);
    s->has_window = 0;
}

static void dismiss_popup(WlClient *c, WlSurface *s) {
    if (s->popup->dismissed) return;
    s->popup->dismissed = 1;
    dismiss_child_popups(c, s->obj_id);
    unmap_window(c, s);
    WlMsg done;
    msg_begin(&done, s->xdg_popup_id, 1); // xdg_popup.popup_done
    client_send(c, &done);
}

static void dismiss_child_popups(WlClient *c, uint32_t parent_id) {
    for (size_t i = c->object_count; i > 0; --i) {
        WlObject *o = &c->objects[i - 1];
        WlSurface *s = o->kind == OBJ_SURFACE ? o->data : NULL;
        if (s && s->popup && s->parent_surface_id == parent_id) dismiss_popup(c, s);
    }
}

static int popup_contains_surface(WlClient *c, WlSurface *popup, WlSurface *surface) {
    while (surface && surface != popup && surface->popup && !surface->popup->dismissed)
        surface = find_surface(c, surface->parent_surface_id);
    return surface == popup;
}

static uint32_t popup_toplevel_id(WlClient *c, WlSurface *s) {
    while (s && s->popup) {
        if (s->popup->dismissed) return 0;
        s = find_surface(c, s->parent_surface_id);
    }
    return s ? s->xdg_toplevel_id : 0;
}

static void remember_input_serial(WlClient *c, WlSurface *s, uint32_t serial) {
    size_t count = sizeof(c->input_serials) / sizeof(*c->input_serials);
    c->input_serials[c->next_input_serial] = (WlInputSerial){serial, popup_toplevel_id(c, s)};
    c->next_input_serial = (c->next_input_serial + 1) % count;
}

static int valid_popup_grab_serial(WlClient *c, WlSurface *parent, uint32_t serial) {
    if (parent->popup && parent->popup->grabbed && parent->popup->grab_serial == serial) return 1;
    uint32_t toplevel = popup_toplevel_id(c, parent);
    if (!toplevel) return 0;
    for (size_t i = 0; i < sizeof(c->input_serials) / sizeof(*c->input_serials); ++i)
        if (c->input_serials[i].serial == serial && c->input_serials[i].toplevel_id == toplevel) return 1;
    return 0;
}

static void dismiss_other_grabs(WaylandCompositor *comp, WlClient *owner, WlSurface *target) {
    for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
        WlClient *c = comp->clients[i];
        if (!c || c->dead) continue;
        int changed = 0;
        for (size_t j = c->object_count; j > 0; --j) {
            WlObject *o = &c->objects[j - 1];
            WlSurface *s = o->kind == OBJ_SURFACE ? o->data : NULL;
            if (s && s->has_window && s->popup && s->popup->grabbed &&
                (c != owner || !popup_contains_surface(c, s, target))) {
                dismiss_popup(c, s);
                changed = 1;
            }
        }
        if (changed) client_flush(c);
    }
}

static HostSurfaceRect surface_geometry(const WlSurface *s, int32_t width, int32_t height) {
    int64_t left = 0, top = 0, right = width, bottom = height;
    for (size_t i = 0; s->is_xdg && i < s->scene.count; ++i) {
        HostSurfaceRect r = s->scene.layers[i].rect;
        int64_t x2 = (int64_t)r.x + r.width, y2 = (int64_t)r.y + r.height;
        if (r.x < left) left = r.x;
        if (r.y < top) top = r.y;
        if (x2 > right) right = x2;
        if (y2 > bottom) bottom = y2;
    }
    HostSurfaceRect full = {surface_coordinate(left), surface_coordinate(top),
                            surface_coordinate(right - left), surface_coordinate(bottom - top)};
    if (!s->is_xdg || s->window_geometry.width <= 0) return full;

    HostSurfaceRect geom = s->window_geometry;
    if (geom.x > left) left = geom.x;
    if (geom.y > top) top = geom.y;
    int64_t x2 = (int64_t)geom.x + geom.width, y2 = (int64_t)geom.y + geom.height;
    if (right > x2) right = x2;
    if (bottom > y2) bottom = y2;
    if (right <= left || bottom <= top) return full;

    return (HostSurfaceRect){left, top, (int32_t)(right - left), (int32_t)(bottom - top)};
}

static HostWindowKind surface_window_kind(const WlSurface *s) {
    if (s->is_popup) return HOST_WINDOW_POPUP;
    if (s->controls_active) return HOST_WINDOW_CLIENT_DECORATED_WITH_CONTROLS;
    return s->is_csd ? HOST_WINDOW_CLIENT_DECORATED : HOST_WINDOW_TITLED;
}

// Subsurface positions and stacking belong to the parent commit. Pixels, input
// and frame callbacks belong to the child's commit, which may wait for an ancestor.
static void copy_subsurface_stack(WlSurface *parent, int from, int to) {
    parent->children[to] = parent->children[from];
    for (WlSurface *child = parent->children[from]; child; child = child->subsurface->placement[from].next)
        child->subsurface->placement[to] = child->subsurface->placement[from];
}

static void stage_subsurface_stack(WlSurface *parent) {
    if (!parent->pending_children) return;
    copy_subsurface_stack(parent, SUB_PENDING, SUB_COMMITTED);
    parent->committed_children = 1;
    parent->pending_children = 0;
}

static void unlink_subsurface(WlSurface *parent, WlSurface *child, int state) {
    WlSurface **link = &parent->children[state];
    while (*link && *link != child) link = &(*link)->subsurface->placement[state].next;
    if (*link) *link = child->subsurface->placement[state].next;
    child->subsurface->placement[state].next = NULL;
}

static void restack_subsurface(WlSurface *child, WlSurface *relative, int above) {
    WlSurface *parent = child->subsurface->parent;
    WlSubsurfacePlacement *placement = &child->subsurface->placement[SUB_PENDING];
    unlink_subsurface(parent, child, SUB_PENDING);
    WlSurface **link = &parent->children[SUB_PENDING];
    if (relative == parent) {
        while (*link && (*link)->subsurface->placement[SUB_PENDING].below_parent)
            link = &(*link)->subsurface->placement[SUB_PENDING].next;
        placement->below_parent = !above;
    } else if (relative) {
        while (*link != relative) link = &(*link)->subsurface->placement[SUB_PENDING].next;
        WlSubsurfacePlacement *neighbor = &relative->subsurface->placement[SUB_PENDING];
        if (above) link = &neighbor->next;
        placement->below_parent = neighbor->below_parent;
    } else {
        while (*link) link = &(*link)->subsurface->placement[SUB_PENDING].next;
    }
    placement->next = *link;
    *link = child;
    parent->pending_children = 1;
}

static int subsurface_is_synchronized(WlSurface *s) {
    for (; s && s->subsurface; s = s->subsurface->parent)
        if (s->subsurface->synchronized) return 1;
    return 0;
}

static WlOutput *output_by_name(WaylandCompositor *comp, uint32_t name) {
    for (size_t i = 0; i < comp->output_count; ++i)
        if (comp->outputs[i].name == name) return &comp->outputs[i];
    return NULL;
}

static WlOutput *output_by_display(WaylandCompositor *comp, uint32_t id) {
    for (size_t i = 0; i < comp->output_count; ++i)
        if (comp->outputs[i].display.id == id) return &comp->outputs[i];
    return NULL;
}

static void output_done(WlClient *c, WlObject *resource) {
    if (!resource || resource->version < 2) return;
    WlMsg m;
    msg_begin(&m, resource->id, 2); // wl_output.done
    client_send(c, &m);
}

static void output_name(const WlOutput *output, char name[32]) {
    snprintf(name, 32, "VMIA-%u", output->name);
}

static void send_xdg_output_info(WlClient *c, WlObject *resource, const WlOutput *output, int initial) {
    HostSurfaceRect bounds = output->display.bounds;
    WlMsg m;
    msg_begin(&m, resource->id, 0); // zxdg_output_v1.logical_position
    msg_i32(&m, bounds.x);
    msg_i32(&m, bounds.y);
    client_send(c, &m);
    msg_begin(&m, resource->id, 1); // zxdg_output_v1.logical_size
    msg_i32(&m, bounds.width);
    msg_i32(&m, bounds.height);
    client_send(c, &m);
    if (resource->version >= 2) {
        if (initial) {
            char name[32];
            output_name(output, name);
            msg_begin(&m, resource->id, 3); // zxdg_output_v1.name
            msg_str(&m, name);
            client_send(c, &m);
        }
        if (initial || resource->version >= 3) {
            msg_begin(&m, resource->id, 4); // zxdg_output_v1.description
            msg_str(&m, output->display.description);
            client_send(c, &m);
        }
    }
    WlObject *base = obj_find(c, resource->related_id);
    if (resource->version < 3 || !base || base->version < 2) {
        msg_begin(&m, resource->id, 2); // zxdg_output_v1.done
        client_send(c, &m);
    }
}

static void send_output_info(WlClient *c, WlObject *resource, const WlOutput *output, int initial) {
    const HostDisplayOutput *display = &output->display;
    WlMsg m;
    msg_begin(&m, resource->id, 0); // wl_output.geometry
    msg_i32(&m, display->bounds.x);
    msg_i32(&m, display->bounds.y);
    msg_i32(&m, display->width_mm);
    msg_i32(&m, display->height_mm);
    msg_i32(&m, 0); // unknown subpixel layout
    msg_str(&m, "macOS");
    msg_str(&m, display->description);
    msg_i32(&m, 0); // AppKit exposes the oriented, upright desktop.
    client_send(c, &m);
    msg_begin(&m, resource->id, 1); // wl_output.mode
    msg_u32(&m, 3); // current | preferred
    msg_i32(&m, surface_coordinate((int64_t)display->bounds.width * display->scale));
    msg_i32(&m, surface_coordinate((int64_t)display->bounds.height * display->scale));
    msg_i32(&m, display->refresh_mhz);
    client_send(c, &m);
    if (resource->version >= 2) {
        msg_begin(&m, resource->id, 3); // wl_output.scale
        msg_i32(&m, display->scale);
        client_send(c, &m);
    }
    if (resource->version >= 4) {
        if (initial) {
            char name[32];
            output_name(output, name);
            msg_begin(&m, resource->id, 4); // wl_output.name
            msg_str(&m, name);
            client_send(c, &m);
        }
        msg_begin(&m, resource->id, 5); // wl_output.description
        msg_str(&m, display->description);
        client_send(c, &m);
    }
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *o = &c->objects[i];
        if (o->kind == OBJ_XDG_OUTPUT && o->aux_id == output->name && o->related_id == resource->id)
            send_xdg_output_info(c, o, output, 0);
    }
    output_done(c, resource);
}

static void send_surface_output(WlClient *c, WlSurface *s, uint32_t output_resource, int entered) {
    WlMsg event;
    msg_begin(&event, s->obj_id, entered ? 0 : 1); // wl_surface.enter/leave
    msg_u32(&event, output_resource);
    client_send(c, &event);
}

static void notify_surface_output(WlClient *c, WlSurface *s, uint32_t name, int entered) {
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *o = &c->objects[i];
        if (o->kind == OBJ_OUTPUT && o->aux_id == name) send_surface_output(c, s, o->id, entered);
    }
}

static int surface_on_output(const WlSurface *s, uint32_t name) {
    for (size_t i = 0; i < s->output_count; ++i)
        if (s->outputs[i] == name) return 1;
    return 0;
}

static int boxes_overlap(HostSurfaceRect a, HostSurfaceRect b) {
    return a.width > 0 && a.height > 0 && b.width > 0 && b.height > 0 &&
           a.x < (int64_t)b.x + b.width && b.x < (int64_t)a.x + a.width &&
           a.y < (int64_t)b.y + b.height && b.y < (int64_t)a.y + a.height;
}

static HostSurfaceRect intersect_boxes(HostSurfaceRect a, HostSurfaceRect b) {
    if (!boxes_overlap(a, b)) return (HostSurfaceRect){0};
    int32_t x = a.x > b.x ? a.x : b.x, y = a.y > b.y ? a.y : b.y;
    int64_t ar = (int64_t)a.x + a.width, br = (int64_t)b.x + b.width;
    int64_t ab = (int64_t)a.y + a.height, bb = (int64_t)b.y + b.height;
    return (HostSurfaceRect){x, y, (int32_t)((ar < br ? ar : br) - x), (int32_t)((ab < bb ? ab : bb) - y)};
}

static void leave_surface_output(WlClient *c, WlSurface *s, size_t index) {
    notify_surface_output(c, s, s->outputs[index], 0);
    s->outputs[index] = s->outputs[--s->output_count];
}

static void clear_surface_outputs(WlClient *c, WlSurface *s) {
    while (s->output_count) leave_surface_output(c, s, s->output_count - 1);
}

static int output_matches(const WlOutput *o, HostSurfaceRect bounds, uint32_t predicted) {
    return predicted ? o->name == predicted : boxes_overlap(bounds, o->display.bounds);
}

static void set_surface_outputs(WlClient *c, WlSurface *s, HostSurfaceRect bounds, uint32_t predicted) {
    WaylandCompositor *comp = c->comp;
    // Enter before leaving so clients can carry their scale across the boundary without falling back to 1x.
    for (size_t i = 0; i < comp->output_count; ++i) {
        WlOutput *o = &comp->outputs[i];
        if (!output_matches(o, bounds, predicted) || surface_on_output(s, o->name)) continue;
        if (s->output_count == s->output_capacity) {
            size_t capacity = s->output_capacity ? s->output_capacity * 2 : 2;
            uint32_t *outputs = realloc(s->outputs, capacity * sizeof(*outputs));
            if (!outputs) { c->dead = 1; return; }
            s->outputs = outputs;
            s->output_capacity = capacity;
        }
        s->outputs[s->output_count++] = o->name;
        notify_surface_output(c, s, o->name, 1);
    }
    for (size_t i = s->output_count; i > 0; --i) {
        WlOutput *o = output_by_name(comp, s->outputs[i - 1]);
        if (!o || !output_matches(o, bounds, predicted)) leave_surface_output(c, s, i - 1);
    }
}

static uint32_t surface_initial_output(WlClient *c, WlSurface *parent) {
    if (parent) {
        const WlOutput *screen = output_by_display(c->comp, parent->location.display_id);
        if (screen) return screen->name;
        if (parent->output_count) return parent->outputs[0];
    }
    return c->comp->output_count ? c->comp->outputs[0].name : 0;
}

static void seed_surface_outputs(WlClient *c, WlSurface *s) {
    WlSurface *parent = find_surface(c, s->popup ? s->parent_surface_id : s->toplevel_parent_id);
    set_surface_outputs(c, s, (HostSurfaceRect){0}, surface_initial_output(c, parent));
    s->output_seeded = 1;
}

static void update_window_outputs(WlClient *c, WlSurface *root) {
    HostWindowLocation location = root->location;
    if (location.revision == c->comp->output_revision && location.revision) {
        set_surface_outputs(c, root, intersect_boxes(location.bounds, location.surface), 0);
    } else if (!location.revision) {
        seed_surface_outputs(c, root);
    } else {
        return;
    }
    for (size_t i = 0; i < root->scene.count; ++i) {
        const HostSurfaceLayer *layer = &root->scene.layers[i];
        WlSurface *child = find_surface(c, layer->id);
        if (!child || !child->subsurface || !child->subsurface->visible) continue;
        if (location.revision) {
            HostSurfaceRect rect = layer->rect;
            rect.x = surface_coordinate((int64_t)location.surface.x + rect.x);
            rect.y = surface_coordinate((int64_t)location.surface.y + rect.y);
            set_surface_outputs(c, child, intersect_boxes(location.bounds, rect), 0);
        } else {
            set_surface_outputs(c, child, (HostSurfaceRect){0}, surface_initial_output(c, root));
        }
    }
}

static void refresh_display_outputs(WaylandCompositor *comp) {
    if (!comp->hal.copy_outputs) return;
    uint64_t revision = 0;
    size_t count = 0;
    HostDisplayOutput *snapshot = comp->hal.copy_outputs(comp->hal.ctx, &count, &revision);
    if ((count && !snapshot) || revision == comp->output_revision) { free(snapshot); return; }
    WlOutput *next = count ? calloc(count, sizeof(*next)) : NULL;
    if (count && !next) { free(snapshot); return; }
    for (size_t i = 0; i < count; ++i) {
        WlOutput *previous = output_by_display(comp, snapshot[i].id);
        next[i] = (WlOutput){previous ? previous->name : comp->next_output_global++, snapshot[i]};
    }
    free(snapshot);

    WlOutput *old = comp->outputs;
    size_t old_count = comp->output_count;
    comp->outputs = next;
    comp->output_count = count;
    comp->output_revision = revision;
    for (size_t ci = 0; ci < WL_MAX_CLIENTS; ++ci) {
        WlClient *c = comp->clients[ci];
        if (!c || c->dead) continue;
        for (size_t i = 0; i < old_count; ++i) {
            uint32_t name = old[i].name;
            if (output_by_name(comp, name)) continue;
            for (size_t j = 0; j < c->object_count; ++j) {
                WlObject *o = &c->objects[j];
                if (o->kind != OBJ_SURFACE) continue;
                WlSurface *s = o->data;
                for (size_t k = 0; k < s->output_count; ++k) {
                    if (s->outputs[k] != name) continue;
                    leave_surface_output(c, s, k);
                    break;
                }
            }
            for (size_t j = 0; j < c->object_count; ++j) {
                WlObject *o = &c->objects[j];
                if (o->kind == OBJ_REGISTRY) {
                    WlMsg m;
                    msg_begin(&m, o->id, 1); // wl_registry.global_remove
                    msg_u32(&m, name);
                    client_send(c, &m);
                } else if ((o->kind == OBJ_OUTPUT || o->kind == OBJ_XDG_OUTPUT) && o->aux_id == name) {
                    o->aux_id = 0; // The client's resource stays valid until it is released.
                }
            }
        }
        for (size_t i = 0; i < count; ++i) {
            WlOutput *o = &next[i];
            const WlOutput *previous = NULL;
            for (size_t j = 0; j < old_count; ++j)
                if (old[j].name == o->name) { previous = &old[j]; break; }
            if (previous && !memcmp(&previous->display, &o->display, sizeof(o->display))) continue;
            for (size_t j = 0; j < c->object_count; ++j) {
                WlObject *resource = &c->objects[j];
                if (!previous && resource->kind == OBJ_REGISTRY) send_output_global(c, resource->id, o);
                else if (resource->kind == OBJ_OUTPUT && resource->aux_id == o->name)
                    send_output_info(c, resource, o, 0);
                else if (resource->kind == OBJ_XDG_OUTPUT && resource->aux_id == o->name && !resource->related_id)
                    send_xdg_output_info(c, resource, o, 0);
            }
        }
        for (size_t i = 0; i < c->object_count; ++i) {
            WlObject *o = &c->objects[i];
            WlSurface *s = o->kind == OBJ_SURFACE ? o->data : NULL;
            if (s && s->output_seeded && !s->location.revision) update_window_outputs(c, s);
        }
        client_flush(c);
    }
    free(old);
}

static void update_subsurface_visibility(WlClient *c, WlSurface *parent, int visible) {
    for (WlSurface *s = parent->children[SUB_CURRENT]; s; s = s->subsurface->placement[SUB_CURRENT].next) {
        WlSubsurface *sub = s->subsurface;
        int mapped = visible && sub->frame.image;
        if (sub->visible != mapped) {
            sub->visible = mapped;
            if (!mapped && c->pointer_focus_surface == s->obj_id) {
                pointer_leave(c);
                c->pointer_buttons = 0;
            }
            if (!mapped) clear_surface_outputs(c, s);
        }
        update_subsurface_visibility(c, s, mapped);
    }
}

static void hide_subsurface_tree(WlClient *c, WlSurface *s) {
    if (s->subsurface && s->subsurface->visible) {
        s->subsurface->visible = 0;
        if (c->pointer_focus_surface == s->obj_id) {
            pointer_leave(c);
            c->pointer_buttons = 0;
        }
        clear_surface_outputs(c, s);
    }
    update_subsurface_visibility(c, s, 0);
}

static WlBuffer *surface_buffer(WlClient *c, uint32_t id) {
    WlObject *o = id ? obj_find(c, id) : NULL;
    return o && o->kind == OBJ_BUFFER ? o->data : NULL;
}

static const uint8_t *buffer_pixels(const WlBuffer *b) {
    WlShmMapping *p = b->pool ? b->pool->mapping : NULL;
    if (!p || !p->mapped || p->mapped == MAP_FAILED || b->offset < 0 ||
        b->width <= 0 || b->height <= 0 || b->stride < (int64_t)b->width * 4 ||
        (uint64_t)b->offset + (uint64_t)b->stride * (uint64_t)b->height > p->size) return NULL;
    return (const uint8_t *)p->mapped + b->offset;
}

static void send_buffer_release(WlClient *c, const WlBuffer *buffer) {
    if (!buffer || buffer->readers || c->dead) return;
    WlMsg release;
    msg_begin(&release, buffer->obj_id, 0); // wl_buffer.release
    client_send(c, &release);
}

static void complete_frame_read(void *context) {
    WlFrameRead *read = context;
    WaylandCompositor *comp = read->comp;
    pthread_mutex_lock(&comp->ev_lock);
    int wake = comp->completed_frames == NULL;
    read->next = comp->completed_frames;
    comp->completed_frames = read;
    pthread_mutex_unlock(&comp->ev_lock);
    if (wake) (void)write(comp->wake_pipe[1], "f", 1);
}

static void drain_frame_reads(WaylandCompositor *comp) {
    // The compositor alone owns Wayland resources and emits release events.
    pthread_mutex_lock(&comp->ev_lock);
    WlFrameRead *reads = comp->completed_frames;
    comp->completed_frames = NULL;
    pthread_mutex_unlock(&comp->ev_lock);
    while (reads) {
        WlFrameRead *read = reads;
        reads = read->next;
        WlBuffer *buffer = read->buffer;
        shm_mapping_unref(read->mapping);
        if (--buffer->readers == 0) {
            WlClient *owner = buffer->owner;
            if (owner) {
                send_buffer_release(owner, buffer);
                client_flush(owner);
            } else {
                free_buffer(buffer);
            }
        }
        free(read);
    }
}

static void present_window_frame(WlClient *c, WlSurface *s, WlBuffer *buffer,
                                 HostWindowFrame frame, const HostSurfaceTree *tree) {
    HostDisplayHal *hal = &c->comp->hal;
    if (hal->win_queue_frame && hal->drain_frames) {
        WlFrameRead *read = malloc(sizeof(*read));
        if (read) {
            *read = (WlFrameRead){.comp = c->comp, .buffer = buffer,
                                  .mapping = buffer->pool ? buffer->pool->mapping : NULL};
            buffer->owner = c;
            ++buffer->readers;
            if (read->mapping) ++read->mapping->refcount;
            hal->win_queue_frame(hal->ctx, s->win_id, frame, tree, complete_frame_read, read);
            return;
        }
    }
    if (hal->win_present_argb && frame.pixels)
        hal->win_present_argb(hal->ctx, s->win_id, frame.pixels, frame.width, frame.height, frame.stride,
                              frame.scale, frame.surface, frame.geometry, frame.kind, frame.has_alpha, frame.timing, tree);
}

static HostSurfaceRect buffer_extent(int32_t width, int32_t height, int32_t dst_w, int32_t dst_h,
                                     int32_t *scale) {
    int32_t divisor = *scale > 0 ? *scale : 1;
    int32_t w = dst_w > 0 ? dst_w : width / divisor;
    int32_t h = dst_h > 0 ? dst_h : height / divisor;
    *scale = dst_w > 0 && width >= dst_w ? (int32_t)(((int64_t)width + dst_w / 2) / dst_w) : divisor;
    return (HostSurfaceRect){.width = w > 0 ? w : width, .height = h > 0 ? h : height};
}

static void publish_pointer_cursor(WlClient *c) {
    WaylandCompositor *comp = c->comp;
    if (comp->pointer_client != c || !comp->pointer_window || !comp->hal.win_set_cursor) return;
    HostPointerCursor cursor = {.kind = c->cursor_kind};
    if (cursor.kind == HOST_CURSOR_BITMAP) {
        WlSurface *s = find_surface(c, c->cursor_surface_id);
        if (s && s->cursor_image.pixels) {
            cursor = s->cursor_image;
            cursor.hotspot_x = c->cursor_hotspot_x;
            cursor.hotspot_y = c->cursor_hotspot_y;
        } else {
            cursor.kind = HOST_CURSOR_HIDDEN;
        }
    }
    comp->hal.win_set_cursor(comp->hal.ctx, comp->pointer_window, cursor);
}

static int update_cursor_pixels(WlSurface *s, const WlBuffer *b, const uint8_t *pixels) {
    HostPointerCursor *cursor = &s->cursor_image;
    size_t row_bytes = (size_t)b->width * 4;
    int alpha = b->format == 0;
    if (cursor->pixels && cursor->width == b->width && cursor->height == b->height && cursor->has_alpha == alpha) {
        int32_t y = 0;
        for (; y < b->height; ++y) {
            const uint8_t *previous = (const uint8_t *)cursor->pixels + (size_t)y * row_bytes;
            if (memcmp(previous, pixels + (size_t)y * b->stride, row_bytes)) break;
        }
        if (y == b->height) return 0;
    }
    uint8_t *copy = realloc((void *)cursor->pixels, row_bytes * (size_t)b->height);
    if (!copy) return 0;
    for (int32_t y = 0; y < b->height; ++y)
        memcpy(copy + (size_t)y * row_bytes, pixels + (size_t)y * b->stride, row_bytes);
    *cursor = (HostPointerCursor){.kind = HOST_CURSOR_BITMAP, .pixels = copy,
                                 .width = b->width, .height = b->height, .has_alpha = alpha};
    return 1;
}

static void commit_cursor(WlClient *c, WlSurface *s) {
    HostPointerCursor *cursor = &s->cursor_image;
    int selected = c->cursor_surface_id == s->obj_id;
    int changed = 0;
    if (s->has_pending_buffer) {
        uint32_t id = s->pending_buffer_id;
        s->has_pending_buffer = 0;
        s->pending_buffer_id = 0;
        if (!id) {
            changed = cursor->pixels != NULL;
            free((void *)cursor->pixels);
            *cursor = (HostPointerCursor){0};
        } else {
            WlBuffer *buffer = surface_buffer(c, id);
            if (buffer) {
                const uint8_t *pixels = buffer_pixels(buffer);
                if (pixels && buffer->format <= 1) changed = update_cursor_pixels(s, buffer, pixels);
                send_buffer_release(c, buffer);
            }
        }
        if (selected && (s->pending_attach_x || s->pending_attach_y)) {
            // In wl_surface versions through 4, attach carries the committed cursor offset.
            c->cursor_hotspot_x = surface_coordinate((int64_t)c->cursor_hotspot_x - s->pending_attach_x);
            c->cursor_hotspot_y = surface_coordinate((int64_t)c->cursor_hotspot_y - s->pending_attach_y);
            changed = 1;
        }
    }
    if (cursor->pixels) {
        double scale = s->buffer_scale > 0 ? s->buffer_scale : 1;
        double width = s->vp_dst_w > 0 ? s->vp_dst_w : cursor->width / scale;
        double height = s->vp_dst_h > 0 ? s->vp_dst_h : cursor->height / scale;
        changed |= cursor->logical_width != width || cursor->logical_height != height;
        cursor->logical_width = width;
        cursor->logical_height = height;
    }
    if (selected && changed) publish_pointer_cursor(c);
    if (s->pending_frame_cb) s->cursor_frame_committed = 1;
}

static void set_pointer_cursor(WlClient *c, uint32_t pointer, uint32_t serial, uint32_t id,
                               int32_t hotspot_x, int32_t hotspot_y) {
    int focused = c->comp->pointer_client == c && c->pointer_focus_surface;
    if (serial != c->pointer_enter_serial || (!focused && (!id || id != c->cursor_surface_id))) return;
    WlSurface *s = find_surface(c, id);
    if (id && !s) return;
    if (s && (s->is_subsurface || s->is_xdg || s->is_drag_icon)) {
        xdg_error(c, pointer, 0, "Cursor surface already has a conflicting role");
        return;
    }
    if (s) s->is_cursor = 1;
    HostCursorKind kind = id ? HOST_CURSOR_BITMAP : HOST_CURSOR_HIDDEN;
    if (c->cursor_kind == kind && c->cursor_surface_id == id &&
        (!id || (c->cursor_hotspot_x == hotspot_x && c->cursor_hotspot_y == hotspot_y))) return;
    c->cursor_kind = kind;
    c->cursor_surface_id = id;
    c->cursor_hotspot_x = hotspot_x;
    c->cursor_hotspot_y = hotspot_y;
    publish_pointer_cursor(c);
}

static void release_subsurface_frame(WlClient *c, WlSurfaceFrame *frame) {
    if (frame->image) c->comp->hal.release_surface_frame(c->comp->hal.ctx, frame->image);
    *frame = (WlSurfaceFrame){0};
}

static void stage_subsurface_commit(WlClient *c, WlSurface *s) {
    WlSubsurface *sub = s->subsurface;
    sub->cached_commit = 1;
    sub->committed_scale = s->buffer_scale;
    sub->committed_dst_w = s->vp_dst_w;
    sub->committed_dst_h = s->vp_dst_h;
    if (s->input_region_pending) {
        region_destroy(sub->committed_input);
        sub->committed_input = s->pending_input_region;
        sub->cached_input = 1;
        s->pending_input_region = NULL;
        s->input_region_pending = 0;
    }
    for (WlSubsurfaceCallback *cb = sub->callbacks; cb; cb = cb->next)
        if (cb->state == SUB_PENDING) cb->state = SUB_COMMITTED;
    if (!s->has_pending_buffer) return;
    uint32_t id = s->pending_buffer_id;
    s->has_pending_buffer = 0;
    s->pending_buffer_id = 0;
    WlBuffer *buffer = surface_buffer(c, id);
    WlSurfaceFrame frame = {0};
    HostDisplayHal *hal = &c->comp->hal;
    if (buffer) {
        const uint8_t *pixels = buffer_pixels(buffer);
        if (pixels && hal->capture_surface_argb && hal->release_surface_frame) {
            frame = (WlSurfaceFrame){.width = buffer->width, .height = buffer->height,
                                     .has_alpha = buffer->format == 0};
            frame.image = hal->capture_surface_argb(hal->ctx, pixels, buffer->width, buffer->height,
                                                     buffer->stride, frame.has_alpha);
        }
        send_buffer_release(c, buffer);
    }
    if (id && !frame.image) return;
    release_subsurface_frame(c, &sub->committed_frame);
    sub->committed_frame = frame;
    sub->cached_buffer = 1;
}

static void add_subsurface_callback(WlClient *c, WlSubsurface *sub, uint32_t id) {
    WlSubsurfaceCallback *cb = calloc(1, sizeof(*cb));
    if (!cb) { c->dead = 1; return; }
    cb->id = id;
    *sub->callback_end = cb;
    sub->callback_end = &cb->next;
}

static void apply_subsurface_commit(WlClient *c, WlSurface *s, WlSurface *root) {
    WlSubsurface *sub = s->subsurface;
    if (!sub->cached_commit) return;
    if (sub->cached_buffer) {
        release_subsurface_frame(c, &sub->frame);
        sub->frame = sub->committed_frame;
        sub->committed_frame = (WlSurfaceFrame){0};
    }
    if (sub->cached_input) {
        region_destroy(s->input_region);
        s->input_region = sub->committed_input;
        sub->committed_input = NULL;
    }
    if (root && (sub->cached_buffer || sub->cached_input || sub->scale != sub->committed_scale ||
                 sub->dst_w != sub->committed_dst_w || sub->dst_h != sub->committed_dst_h))
        root->scene_dirty = 1;
    sub->scale = sub->committed_scale;
    sub->dst_w = sub->committed_dst_w;
    sub->dst_h = sub->committed_dst_h;
    sub->cached_commit = sub->cached_buffer = sub->cached_input = 0;
    for (WlSubsurfaceCallback *cb = sub->callbacks; cb; cb = cb->next)
        if (cb->state == SUB_COMMITTED) cb->state = SUB_CURRENT;
}

static void apply_subsurface_children(WlClient *c, WlSurface *s, WlSurface *root, int inherited_sync) {
    if (s->committed_children) {
        copy_subsurface_stack(s, SUB_COMMITTED, SUB_CURRENT);
        s->committed_children = 0;
        if (root) root->scene_dirty = 1;
    }
    for (WlSurface *child = s->children[SUB_CURRENT]; child; child = child->subsurface->placement[SUB_CURRENT].next) {
        if (inherited_sync || child->subsurface->synchronized) {
            apply_subsurface_commit(c, child, root);
            apply_subsurface_children(c, child, root, 1);
        }
    }
}

static void flush_desynchronized_branch(WlClient *c, WlSurface *s, WlSurface *root) {
    if (s->subsurface->cached_commit) {
        apply_subsurface_commit(c, s, root);
        apply_subsurface_children(c, s, root, 0);
    }
    for (WlSurface *child = s->children[SUB_PENDING]; child; child = child->subsurface->placement[SUB_PENDING].next)
        if (!child->subsurface->synchronized) flush_desynchronized_branch(c, child, root);
}

static int collect_subsurface_scene(WlSubsurfaceScene *scene, WlSurface *s, int64_t x, int64_t y) {
    WlSurface *child = s->children[SUB_CURRENT];
    for (; child && child->subsurface->placement[SUB_CURRENT].below_parent;
         child = child->subsurface->placement[SUB_CURRENT].next) {
        WlSubsurfacePlacement p = child->subsurface->placement[SUB_CURRENT];
        if (child->subsurface->frame.image && collect_subsurface_scene(scene, child, x + p.x, y + p.y)) return -1;
    }
    if (s->subsurface) {
        WlSubsurface *sub = s->subsurface;
        if (scene->count == scene->capacity) {
            size_t capacity = scene->capacity ? scene->capacity * 2 : 8;
            HostSurfaceLayer *layers = realloc(scene->layers, capacity * sizeof(*layers));
            if (!layers) return -1;
            scene->capacity = capacity;
            scene->layers = layers;
        }
        int32_t scale = sub->scale;
        HostSurfaceRect rect = buffer_extent(sub->frame.width, sub->frame.height, sub->dst_w, sub->dst_h, &scale);
        s->pointer_extent = rect;
        rect.x = surface_coordinate(x);
        rect.y = surface_coordinate(y);
        sub->root_x = rect.x;
        sub->root_y = rect.y;
        scene->layers[scene->count++] = (HostSurfaceLayer){s->obj_id, rect, sub->frame.image, scale, sub->frame.has_alpha};
    } else {
        scene->root_index = scene->count;
    }
    for (; child; child = child->subsurface->placement[SUB_CURRENT].next) {
        WlSubsurfacePlacement p = child->subsurface->placement[SUB_CURRENT];
        if (child->subsurface->frame.image && collect_subsurface_scene(scene, child, x + p.x, y + p.y)) return -1;
    }
    return 0;
}

static int prepare_subsurface_scene(WlClient *c, WlSurface *s, HostSurfaceTree *tree) {
    if (!s->scene_dirty) return 0;
    WlSubsurfaceScene *scene = &s->scene;
    scene->count = scene->root_index = 0;
    if (collect_subsurface_scene(scene, s, 0, 0) < 0) { c->dead = 1; return 0; }
    *tree = (HostSurfaceTree){scene->layers, scene->count, scene->root_index};
    s->scene_dirty = 0;
    return 1;
}

static void place_surface_popup(WlClient *c, WlSurface *s) {
    HostDisplayHal *hal = &c->comp->hal;
    WlSurface *parent = find_surface(c, s->parent_surface_id);
    if (!parent || !parent->has_window || !hal->win_place_popup) return;
    int accepts_input = surface_has_input(s);
    for (size_t i = 0; !accepts_input && i < s->scene.count; ++i) {
        WlSurface *child = find_surface(c, s->scene.layers[i].id);
        accepts_input = child && surface_has_input(child);
    }
    hal->win_place_popup(hal->ctx, s->win_id, parent->win_id,
                         s->popup->geometry, s->popup->grabbed, accepts_input);
}

static void publish_subsurface_scene(WlClient *c, WlSurface *root) {
    if (!root || !root->has_window || c->dead || awaiting_final_resize(root)) return;
    HostSurfaceTree tree;
    if (!prepare_subsurface_scene(c, root, &tree)) return;
    update_subsurface_visibility(c, root, 1);
    update_window_outputs(c, root);
    HostDisplayHal *hal = &c->comp->hal;
    if (hal->win_set_subsurfaces) {
        HostSurfaceRect geometry = surface_geometry(root, root->pointer_extent.width, root->pointer_extent.height);
        hal->win_set_subsurfaces(hal->ctx, root->win_id, geometry, surface_window_kind(root), &tree);
    }
    if (root->popup) place_surface_popup(c, root);
}

static void destroy_subsurface(WlClient *c, WlSurface *s) {
    WlSubsurface *sub = s->subsurface;
    WlSurface *root = surface_root(s);
    hide_subsurface_tree(c, s);
    if (sub->parent) {
        for (int stage = 0; stage < SUB_STATE_COUNT; ++stage) unlink_subsurface(sub->parent, s, stage);
    }
    s->subsurface = NULL;
    release_subsurface_frame(c, &sub->frame);
    release_subsurface_frame(c, &sub->committed_frame);
    region_destroy(sub->committed_input);
    while (sub->callbacks) {
        WlSubsurfaceCallback *cb = sub->callbacks;
        sub->callbacks = cb->next;
        if (!c->dead) obj_remove(c, cb->id, 1);
        free(cb);
    }
    free(sub);
    if (root) {
        root->scene_dirty = 1;
        publish_subsurface_scene(c, root);
    }
}

static void orphan_subsurfaces(WlClient *c, WlSurface *s) {
    hide_subsurface_tree(c, s);
    WlSurface *child = s->children[SUB_PENDING];
    while (child) {
        WlSubsurface *sub = child->subsurface;
        child = sub->placement[SUB_PENDING].next;
        sub->parent = NULL;
        memset(sub->placement, 0, sizeof(sub->placement));
    }
    memset(s->children, 0, sizeof(s->children));
}

static void configure_window_controls(WlClient *c, WlSurface *s) {
    if (!s->controls_id) return;
    int offered = s->xdg_toplevel_id && !s->fullscreen && s->decoration_mode != DECORATION_SERVER;
    if (s->controls_serial && offered == s->controls_offered) return;
    s->controls_offered = offered;
    s->controls_acked = 0;
    s->controls_serial = ++c->comp->next_serial;
    HostSurfaceRect rect = offered ? c->comp->window_controls_area : (HostSurfaceRect){0};
    WlMsg msg;
    msg_begin(&msg, s->controls_id, 0); // vmia_toplevel_controls_v1.configure
    msg_u32(&msg, s->controls_serial);
    msg_i32(&msg, rect.x);
    msg_i32(&msg, rect.y);
    msg_i32(&msg, rect.width);
    msg_i32(&msg, rect.height);
    client_send(c, &msg);
}

static void invalid_window_size_limits(WlClient *c, const WlSurface *s) {
    xdg_error(c, s->xdg_toplevel_id, 2, "Invalid toplevel size limits");
}

static int commit_window_size_limits(WlClient *c, WlSurface *s) {
    HostWindowSizeLimits limits = s->pending_size_limits;
    if (memcmp(&limits, &s->size_limits, sizeof(limits)) == 0) return 0;
    if ((limits.max_width && limits.min_width > limits.max_width) ||
        (limits.max_height && limits.min_height > limits.max_height)) {
        invalid_window_size_limits(c, s);
        return -1;
    }
    s->size_limits = limits;
    if (s->has_window && c->comp->hal.win_set_size_limits)
        c->comp->hal.win_set_size_limits(c->comp->hal.ctx, s->win_id, limits);
    return 0;
}

static void surface_commit(WlClient *c, WlSurface *s) {
    if (s->is_cursor) {
        commit_cursor(c, s);
        return;
    }
    if (s->is_drag_icon) {
        // AppKit owns the native drag image. Guest icon buffers can be released immediately.
        if (s->has_pending_buffer)
            send_buffer_release(c, surface_buffer(c, s->pending_buffer_id));
        s->has_pending_buffer = 0;
        s->pending_buffer_id = 0;
        return;
    }
    stage_subsurface_stack(s);
    if (s->is_subsurface) {
        if (!s->subsurface) return;
        stage_subsurface_commit(c, s);
        if (!subsurface_is_synchronized(s)) {
            WlSurface *root = surface_root(s);
            apply_subsurface_commit(c, s, root);
            apply_subsurface_children(c, s, root, 0);
            publish_subsurface_scene(c, root);
        }
        return;
    }
    apply_subsurface_children(c, s, s, 0);

    if (!s->is_xdg) {
        // A client can commit its cursor image before assigning the cursor role.
        // Keep the image available without mapping a host window for the surface.
        commit_cursor(c, s);
        return;
    }
    if (!s->xdg_popup_id && !s->xdg_toplevel_id) return;
    int popup_placed = s->popup && s->popup->acked_geometry.width;
    if (popup_placed) {
        s->popup->geometry = s->popup->acked_geometry;
        s->popup->acked_geometry = (HostSurfaceRect){0};
    }
    if (s->has_window && s->has_pending_buffer && !s->pending_buffer_id) {
        s->has_pending_buffer = 0;
        if (s->popup) {
            dismiss_popup(c, s);
        } else {
            dismiss_child_popups(c, s->obj_id);
            unmap_window(c, s);
            s->xdg_configured = 0;
            s->resize = (WlLiveResize){0};
            s->resize_final_us = 0;
            s->layout_deferred = 0;
            s->acked_configure = 0;
            s->maximized = 0;
            s->fullscreen = s->fullscreen_on_map = 0;
            s->fullscreen_output = 0;
            s->is_csd = s->decoration_mode == DECORATION_CLIENT;
            s->title[0] = '\0';
            s->pending_window_geometry = s->window_geometry = (HostSurfaceRect){0};
            s->pending_size_limits = s->size_limits = (HostWindowSizeLimits){0};
        }
        return;
    }
    uint64_t commit_us = resize_trace_stamp(s);
    if (commit_window_size_limits(c, s) != 0) return;
    if (s->resize.phase == RESIZE_WAIT_COMMIT)
        s->resize.phase = RESIZE_WAIT_FRAME;
    int layout_changed = s->layout_deferred || s->pending_window_geometry.width > 0 || s->decoration_acked;
    if (s->pending_window_geometry.width > 0) {
        s->window_geometry = s->pending_window_geometry;
        s->pending_window_geometry = (HostSurfaceRect){0};
        if (!s->decoration_mode && (s->window_geometry.x > 0 || s->window_geometry.y > 0))
            s->is_csd = 1;
    }
    if (s->decoration_acked) {
        s->decoration_mode = s->decoration_acked;
        s->is_csd = s->decoration_mode == DECORATION_CLIENT;
        s->decoration_acked = 0;
    }
    configure_window_controls(c, s);
    if (s->controls_active && (!s->controls_id || !s->controls_offered || !s->controls_acked)) {
        s->controls_active = 0;
        layout_changed = 1;
    }
    int popup_input_changed = 0;
    if (s->input_region_pending) {
        int had_input = s->popup && surface_has_input(s);
        region_destroy(s->input_region);
        s->input_region = s->pending_input_region;
        s->pending_input_region = NULL;
        s->input_region_pending = 0;
        popup_input_changed = s->popup && had_input != surface_has_input(s);
    }
    if (wl_debug_enabled()) {
        fprintf(stderr, "[wl] surface_commit surf=%u xdg=%d conf=%d has_buf=%d sub=%d parent=%u title='%s'\n",
                s->obj_id, s->is_xdg, s->xdg_configured, s->has_pending_buffer, s->is_subsurface,
                s->parent_surface_id, s->title);
    }
    // Announce the placement output before the first configure so clients can size their first buffer.
    if (s->is_xdg && !s->xdg_configured && (!s->popup || !s->popup->dismissed)) {
        if (s->popup) {
            WlSurface *parent = find_surface(c, s->parent_surface_id);
            if (!parent || !parent->has_window) { dismiss_popup(c, s); return; }
        }
        seed_surface_outputs(c, s);
        if (s->popup) configure_popup(c, s, NULL);
        else send_xdg_configure(c, s, 0, 0, 1, 0, 0);
    }

    HostDisplayHal *hal = &c->comp->hal;
    HostSurfaceTree tree;
    int awaiting_final = awaiting_final_resize(s);
    s->layout_deferred = awaiting_final && layout_changed;
    int tree_changed = !awaiting_final && prepare_subsurface_scene(c, s, &tree);
    int presented = 0;
    int first_map = 0;
    if (s->has_pending_buffer) {
        uint32_t buf_id = s->pending_buffer_id;
        s->has_pending_buffer = 0;
        s->pending_buffer_id = 0;
        WlBuffer *buffer = surface_buffer(c, buf_id);
        if (buffer) {
            const uint8_t *pixels = buffer_pixels(buffer);
            int has_frame = pixels || buffer->native_surface;
            int skip_window = s->popup && (s->popup->dismissed || !s->popup->geometry.width);
            if (pixels && awaiting_final && commit_us && c->comp->trace_resize) {
                fprintf(stderr, "resize_trace stage=discard window=%u serial=%u superseded_by=%u stamp_us=%" PRIu64 "\n",
                        s->win_id, s->acked_configure, s->resize_final_serial, commit_us);
            }
            if (has_frame && !skip_window && !awaiting_final) {
                int32_t scale = s->buffer_scale;
                HostSurfaceRect surface = buffer_extent(buffer->width, buffer->height, s->vp_dst_w, s->vp_dst_h, &scale);
                HostSurfaceRect geometry = surface_geometry(s, surface.width, surface.height);
                if (s->controls_offered && s->controls_acked) s->controls_active = 1;
                HostWindowKind kind = surface_window_kind(s);
                if (!s->has_window) {
                    s->win_id = ++c->comp->next_win_id;
                    s->width = geometry.width;
                    s->height = geometry.height;
                    const char *title = s->title[0] ? s->title : "VMIA";
                    if (hal->win_create && hal->win_create(hal->ctx, s->win_id, title, kind, surface,
                                                            geometry, s->size_limits, s->xdg_toplevel_id != 0,
                                                            toplevel_relation(c, s)) == 0) {
                        s->has_window = 1;
                        first_map = 1;
                        release_modal_pointer(c, s);
                        if (s->popup) popup_placed = 1;
                        if (s->scene.count && !tree_changed) {
                            tree = (HostSurfaceTree){s->scene.layers, s->scene.count, s->scene.root_index};
                            tree_changed = 1;
                        }
                    }
                }
                if (s->has_window) s->pointer_extent = surface;
                if (s->has_window && (hal->win_present_argb || (hal->win_queue_frame && hal->drain_frames))) {
                    HostFrameTiming timing = {.commit_us = commit_us, .configure_serial = s->acked_configure};
                    int complete_geometry = !s->window_geometry.width ||
                        (geometry.width == s->window_geometry.width && geometry.height == s->window_geometry.height);
                    if (s->resize_final_us && complete_geometry &&
                        (int32_t)(s->acked_configure - s->resize_final_serial) >= 0)
                        timing.resize_finished_us = s->resize_final_us;
                    if (commit_us && c->comp->resize_trace.emit)
                        c->comp->resize_trace.emit(c->comp->resize_trace.ctx, (HostResizeEvent){
                            .stamp_us = commit_us, .window = s->win_id, .serial = timing.configure_serial,
                            .detail = (uint32_t)!complete_geometry,
                            .stage = HOST_RESIZE_COMMIT});
                    if (commit_us && c->comp->trace_resize) {
                        fprintf(stderr, "resize_trace stage=commit window=%u serial=%u width=%d height=%d "
                                        "stamp_us=%" PRIu64 "\n",
                                s->win_id, timing.configure_serial, geometry.width, geometry.height, commit_us);
                    }
                    present_window_frame(c, s, buffer, (HostWindowFrame){
                        .pixels = pixels, .native_surface = buffer->native_surface,
                        .width = buffer->width, .height = buffer->height, .stride = buffer->stride,
                        .scale = scale, .surface = surface, .geometry = geometry, .kind = kind,
                        .has_alpha = buffer->format == 0, .timing = timing}, tree_changed ? &tree : NULL);
                    presented = 1;
                    if (s->resize.phase == RESIZE_WAIT_FRAME && complete_geometry)
                        live_resize_frame_ready(&s->resize, now_ms());
                }
            }
            send_buffer_release(c, buffer);
        }
    }

    if (s->has_window && tree_changed) update_subsurface_visibility(c, s, 1);
    if (first_map || (s->has_window && tree_changed)) update_window_outputs(c, s);
    if (!awaiting_final && s->has_window && !presented && (tree_changed || layout_changed)) {
        HostSurfaceRect geometry = surface_geometry(s, s->pointer_extent.width, s->pointer_extent.height);
        HostWindowKind kind = surface_window_kind(s);
        if (tree_changed && hal->win_set_subsurfaces)
            hal->win_set_subsurfaces(hal->ctx, s->win_id, geometry, kind, &tree);
        else if (layout_changed && hal->win_set_layout)
            hal->win_set_layout(hal->ctx, s->win_id, geometry, kind);
    }
    if (s->has_window && s->popup && (popup_placed || popup_input_changed || tree_changed)) place_surface_popup(c, s);
    if (first_map && s->fullscreen_on_map) {
        s->fullscreen_on_map = 0;
        const WlOutput *output = output_by_name(c->comp, s->fullscreen_output);
        if (hal->win_set_fullscreen) hal->win_set_fullscreen(hal->ctx, s->win_id, 1, output ? output->display.id : 0);
        s->fullscreen_output = 0;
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
// wl_data_device Selection and Clipboard Transfers
// ============================================================================

static const struct {
    HostClipboardFormat format;
    const char *name;
} clipboard_mimes[] = {
    {HOST_CLIPBOARD_TEXT, "text/plain;charset=utf-8"},
    {HOST_CLIPBOARD_TEXT, "UTF8_STRING"},
    {HOST_CLIPBOARD_TEXT, "text/plain"},
    {HOST_CLIPBOARD_HTML, "text/html"},
    {HOST_CLIPBOARD_RTF, "text/rtf"},
    {HOST_CLIPBOARD_RTF, "application/rtf"},
    {HOST_CLIPBOARD_PNG, "image/png"},
    {HOST_CLIPBOARD_TIFF, "image/tiff"},
    {HOST_CLIPBOARD_JPEG, "image/jpeg"},
};

static const char file_uri_mime[] = "text/uri-list";
static const char copied_files_mime[] = "x-special/gnome-copied-files";

static WlClipboard *clipboard_create(void) {
    WlClipboard *clipboard = calloc(1, sizeof(*clipboard));
    if (clipboard) clipboard->references = 1;
    return clipboard;
}

static void clipboard_release(WlClipboard *clipboard) {
    if (!clipboard || --clipboard->references) return;
    for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i) free(clipboard->data[i].bytes);
    free(clipboard);
}

static int clipboard_has_data(const WlClipboard *clipboard) {
    if (!clipboard) return 0;
    if (clipboard->host_files_revision) return 1;
    for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i)
        if (clipboard->data[i].bytes) return 1;
    return 0;
}

static void advertise_clipboard(WlClient *c, uint32_t device) {
    WaylandCompositor *comp = c->comp;
    WlObject *obj = obj_find(c, device);
    if (!obj || c->dead || comp->keyboard_client != c) return;
    uint32_t version = obj->version;
    uint32_t offer_id = 0;
    WlMsg msg;
    if (clipboard_has_data(comp->clipboard)) {
        WlDataOffer *offer = malloc(sizeof(*offer));
        if (!offer) return;
        offer_id = 0xff000000u + c->next_server_id++;
        *offer = (WlDataOffer){.generation = comp->clipboard_generation, .device = device};
        if (!obj_add(c, offer_id, OBJ_DATA_OFFER, version, offer)) {
            free(offer);
            return;
        }

        msg_begin(&msg, device, 0); // data_offer
        msg_u32(&msg, offer_id);
        client_send(c, &msg);
        for (size_t i = 0; i < sizeof(clipboard_mimes) / sizeof(clipboard_mimes[0]); ++i) {
            if (!comp->clipboard->data[clipboard_mimes[i].format].bytes) continue;
            msg_begin(&msg, offer_id, 0); // offer
            msg_str(&msg, clipboard_mimes[i].name);
            client_send(c, &msg);
        }
        if (comp->clipboard->host_files_revision) {
            msg_begin(&msg, offer_id, 0);
            msg_str(&msg, file_uri_mime);
            client_send(c, &msg);
            msg_begin(&msg, offer_id, 0);
            msg_str(&msg, copied_files_mime);
            client_send(c, &msg);
        }
    }
    obj->aux_id = offer_id;
    msg_begin(&msg, device, 5); // selection
    msg_u32(&msg, offer_id);
    client_send(c, &msg);
}

static void advertise_focused_clipboard(WaylandCompositor *comp) {
    WlClient *c = comp->keyboard_client;
    if (!c || c->dead) return;
    for (size_t i = 0; i < c->data_device_count; ++i) advertise_clipboard(c, c->data_device_ids[i]);
    client_flush(c);
}

static void replace_clipboard(WaylandCompositor *comp, WlClipboard *clipboard) {
    clipboard_release(comp->clipboard);
    comp->clipboard = clipboard;
    ++comp->clipboard_generation;
    advertise_focused_clipboard(comp);
}

static void reset_clipboard_import(WlClipboardImport *import) {
    for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i)
        if (import->reads[i].active) close(import->reads[i].fd);
    clipboard_release(import->clipboard);
    *import = (WlClipboardImport){0};
}

static void cancel_selection_source(WaylandCompositor *comp) {
    WlClient *previous = comp->selection_client;
    if (previous && !previous->dead && obj_find(previous, comp->selection_source)) {
        WlMsg msg;
        msg_begin(&msg, comp->selection_source, 2); // wl_data_source.cancelled
        client_send(previous, &msg);
        client_flush(previous);
    }
    comp->selection_client = NULL;
    comp->selection_source = 0;
}

static void clipboard_source_destroyed(WlClient *c, uint32_t id) {
    if (c->comp->selection_client != c || c->comp->selection_source != id) return;
    // An already requested transfer owns its pipe and can finish after the source is destroyed.
    c->comp->selection_client = NULL;
    c->comp->selection_source = 0;
}

static void refresh_host_clipboard(WaylandCompositor *comp) {
    if (!comp->hal.clipboard_copy) return;
    WlClipboard *clipboard = clipboard_create();
    if (!clipboard) return;
    int has_files = 0;
    if (!comp->hal.clipboard_copy(comp->hal.ctx, &comp->host_clipboard_revision, clipboard->data, &has_files)) {
        clipboard_release(clipboard);
        return;
    }
    if (has_files && comp->hal.clipboard_receive_files) clipboard->host_files_revision = comp->host_clipboard_revision;
    cancel_selection_source(comp);
    reset_clipboard_import(&comp->clipboard_import);
    replace_clipboard(comp, clipboard);
}

static void export_clipboard(WaylandCompositor *comp, WlClipboard *clipboard) {
    HostClipboardData empty[HOST_CLIPBOARD_FORMAT_COUNT] = {0};
    if (comp->hal.clipboard_write)
        comp->hal.clipboard_write(comp->hal.ctx, comp->host_clipboard_revision, clipboard ? clipboard->data : empty);
    replace_clipboard(comp, clipboard);
}

static int request_source_data(WlClient *c, uint32_t source, const char *mime) {
    int fds[2];
    if (pipe(fds) != 0) return -1;
    WlMsg msg;
    msg_begin(&msg, source, 1); // wl_data_source.send
    msg_str(&msg, mime);
    int queued = fcntl(fds[0], F_SETFD, FD_CLOEXEC) == 0 && fcntl(fds[1], F_SETFD, FD_CLOEXEC) == 0 &&
        fcntl(fds[0], F_SETFL, O_NONBLOCK) == 0 && client_send_with_fd(c, &msg, fds[1]) == 0;
    close(fds[1]);
    if (queued) return fds[0];
    close(fds[0]);
    return -1;
}

static void request_clipboard_format(WlClient *c, uint32_t source, const char *mime, HostClipboardFormat format) {
    int fd = request_source_data(c, source, mime);
    if (fd < 0) return;
    WlClipboardImport *import = &c->comp->clipboard_import;
    import->reads[format] = (WlClipboardRead){.fd = fd, .active = 1};
    ++import->pending;
}

static void select_clipboard(WlClient *c, uint32_t id) {
    WaylandCompositor *comp = c->comp;
    if (comp->keyboard_client != c && (id || comp->selection_client != c)) return;
    if (id && comp->selection_client == c && comp->selection_source == id) return;
    WlObject *obj = id ? obj_find(c, id) : NULL;
    WlDataSource *source = obj && obj->kind == OBJ_DATA_SOURCE ? obj->data : NULL;
    if (id && (!source || source->drag_used || source->selected)) return;

    cancel_selection_source(comp);
    reset_clipboard_import(&comp->clipboard_import);
    if (!source) {
        export_clipboard(comp, NULL);
        return;
    }
    source->selected = 1;
    comp->selection_client = c;
    comp->selection_source = id;
    WlClipboardImport *import = &comp->clipboard_import;
    import->clipboard = clipboard_create();
    if (!import->clipboard) return;
    import->last_read = now_ms();

    const char *chosen[HOST_CLIPBOARD_FORMAT_COUNT] = {0};
    for (size_t i = 0; i < sizeof(clipboard_mimes) / sizeof(clipboard_mimes[0]); ++i) {
        HostClipboardFormat format = clipboard_mimes[i].format;
        if (chosen[format]) continue;
        for (size_t j = 0; j < source->mime_count; ++j) {
            if (!strcasecmp(clipboard_mimes[i].name, source->mimes[j])) {
                chosen[format] = source->mimes[j];
                break;
            }
        }
    }
    for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i)
        if (chosen[i]) request_clipboard_format(c, id, chosen[i], (HostClipboardFormat)i);
    if (!import->pending) reset_clipboard_import(import);
}

static void reset_data_write(WlDataWrite *transfer) {
    if (!transfer->data) return;
    close(transfer->fd);
    if (transfer->clipboard) clipboard_release(transfer->clipboard);
    else free((void *)transfer->data);
    *transfer = (WlDataWrite){0};
}

// Clipboard data is owned by an immutable snapshot. A file offer provides an owned URI buffer.
static int queue_data_write(WaylandCompositor *comp, int fd, WlClipboard *clipboard, const void *data, size_t length) {
    if (!data || !length) return 0;
    for (size_t i = 0; i < WL_DATA_WRITES; ++i) {
        WlDataWrite *transfer = &comp->data_writes[i];
        if (transfer->data) continue;
#ifdef F_SETNOSIGPIPE
        if (fcntl(fd, F_SETNOSIGPIPE, 1) < 0) return 0;
#endif
        int flags = fcntl(fd, F_GETFL);
        if (flags < 0 || fcntl(fd, F_SETFL, flags | O_NONBLOCK) < 0) return 0;
        *transfer = (WlDataWrite){.clipboard = clipboard, .fd = fd, .data = data, .length = length, .last_write = now_ms()};
        if (clipboard) ++clipboard->references;
        return 1;
    }
    return 0;
}

static int receive_clipboard(WlClient *c, uint32_t id, const WlDataOffer *offer, const char *mime, int fd) {
    WaylandCompositor *comp = c->comp;
    if (!offer || !comp->clipboard || comp->keyboard_client != c || offer->generation != comp->clipboard_generation) return 0;
    WlObject *device = obj_find(c, offer->device);
    if (!device || device->kind != OBJ_DATA_DEVICE || device->aux_id != id) return 0;
    if (comp->clipboard->host_files_revision &&
        (!strcmp(mime, file_uri_mime) || !strcmp(mime, copied_files_mime))) {
        return comp->hal.clipboard_receive_files(comp->hal.ctx, comp->clipboard->host_files_revision,
                                                 !strcmp(mime, copied_files_mime), fd);
    }
    for (size_t i = 0; i < sizeof(clipboard_mimes) / sizeof(clipboard_mimes[0]); ++i) {
        if (!strcmp(mime, clipboard_mimes[i].name)) {
            const HostClipboardData *item = &comp->clipboard->data[clipboard_mimes[i].format];
            return queue_data_write(comp, fd, comp->clipboard, item->bytes, item->length);
        }
    }
    return 0;
}

// ============================================================================
// Host File Drops
// ============================================================================

enum { DND_COPY = 1, DND_ACTIONS = 7 };

static void set_file_drag_status(WaylandCompositor *comp, HostFileDragStatus status) {
    WlFileDrag *drag = &comp->file_drag;
    if (drag->id && comp->hal.win_set_file_drag_status)
        comp->hal.win_set_file_drag_status(comp->hal.ctx, drag->window, drag->id, status);
}

static void leave_file_drag_target(WaylandCompositor *comp) {
    WlFileDrag *drag = &comp->file_drag;
    WlClient *client = drag->client;
    if (client && !client->dead && obj_find(client, drag->device)) {
        WlMsg msg;
        msg_begin(&msg, drag->device, 2); // leave
        client_send(client, &msg);
        client_flush(client);
    }
    drag->client = NULL;
    drag->device = drag->surface = drag->offer = 0;
}

static void cancel_file_drag(WaylandCompositor *comp) {
    WlFileDrag *drag = &comp->file_drag;
    if (!drag->id) return;
    set_file_drag_status(comp, HOST_FILE_DRAG_REJECTED);
    leave_file_drag_target(comp);
    free(drag->uris);
    *drag = (WlFileDrag){0};
}

static void release_file_drag_resource(WlClient *c, WlObjKind kind, uint32_t id) {
    WlFileDrag *drag = &c->comp->file_drag;
    if (drag->client != c ||
        !((kind == OBJ_SURFACE && drag->surface == id) ||
          (kind == OBJ_DATA_DEVICE && drag->device == id) ||
          (kind == OBJ_DATA_OFFER && drag->offer == id))) return;
    if (drag->staging) {
        cancel_file_drag(c->comp);
        return;
    }
    set_file_drag_status(c->comp, HOST_FILE_DRAG_REJECTED);
    leave_file_drag_target(c->comp);
}

static int file_drag_offer_is_target(WlClient *c, uint32_t id, const WlDataOffer *offer) {
    const WlFileDrag *drag = &c->comp->file_drag;
    return offer && offer->drag_id && drag->id == offer->drag_id && drag->client == c && drag->offer == id;
}

static void send_file_drag_action(WlClient *c, uint32_t id, const WlDataOffer *offer) {
    WlMsg msg;
    msg_begin(&msg, id, 2); // action
    msg_u32(&msg, offer->action);
    client_send(c, &msg);
}

static void handle_file_drag_offer_request(WlClient *c, WlObject *obj, uint16_t opcode, WlReader *reader) {
    WlDataOffer *offer = obj->data;
    if (!offer || !offer->drag_id || offer->finished) return;
    if (opcode == 3 && obj->version >= 3) { // finish
        if (offer->dropped_uris && offer->accepted && offer->action == DND_COPY) {
            free(offer->dropped_uris);
            offer->dropped_uris = NULL;
            offer->finished = 1;
        }
        return;
    }
    if (!file_drag_offer_is_target(c, obj->id, offer)) return;
    if (opcode == 0) { // accept
        uint32_t serial;
        char mime[64];
        if (rd_u32(reader, &serial) != 0 || serial != offer->enter_serial || rd_str(reader, mime, sizeof(mime)) != 0) return;
        offer->accepted = !strcmp(mime, file_uri_mime);
        if (obj->version < 3) offer->action = offer->accepted ? DND_COPY : 0;
    } else if (opcode == 4 && obj->version >= 3) { // set_actions
        uint32_t actions, preferred;
        if (rd_u32(reader, &actions) != 0 || rd_u32(reader, &preferred) != 0 ||
            (actions & ~DND_ACTIONS) || (preferred & ~actions) || (preferred && (preferred & (preferred - 1)))) return;
        uint32_t action = actions & DND_COPY;
        if (offer->action != action) {
            offer->action = action;
            send_file_drag_action(c, obj->id, offer);
        }
    } else {
        return;
    }
    if (!c->comp->file_drag.staging)
        set_file_drag_status(c->comp, offer->accepted && offer->action == DND_COPY ?
                             HOST_FILE_DRAG_COPY : HOST_FILE_DRAG_REJECTED);
}

static int receive_file_drag(WlClient *c, uint32_t id, const WlDataOffer *offer, const char *mime, int fd) {
    if (offer->finished || strcmp(mime, file_uri_mime)) return 0;
    const char *uris = offer->dropped_uris;
    if (!uris && file_drag_offer_is_target(c, id, offer)) uris = c->comp->file_drag.uris;
    if (!uris) return 0;
    char *copy = strdup(uris);
    if (!copy) return 0;
    if (queue_data_write(c->comp, fd, NULL, copy, strlen(copy))) return 1;
    free(copy);
    return 0;
}

// ============================================================================
// Guest File Exports
// ============================================================================

static WlObject *file_export_source(const WlFileExport *drag) {
    WlObject *source = drag->client && !drag->client->dead ? obj_find(drag->client, drag->source) : NULL;
    return source && source->kind == OBJ_DATA_SOURCE ? source : NULL;
}

static void send_file_export_result(WlFileExport *drag, uint16_t opcode) {
    WlMsg msg;
    msg_begin(&msg, drag->source, opcode);
    client_send(drag->client, &msg);
}

static void finish_file_export(WaylandCompositor *comp, int copied, int cancel_native) {
    WlFileExport *drag = &comp->file_export;
    if (!drag->id) return;
    WlObject *source = file_export_source(drag);
    if (source) {
        if (!copied) send_file_export_result(drag, 2); // cancelled
        else if (source->version >= 3) send_file_export_result(drag, 4); // dnd_finished
        client_flush(drag->client);
    }
    if (cancel_native && drag->phase != EXPORT_READING && comp->hal.win_cancel_file_export)
        comp->hal.win_cancel_file_export(comp->hal.ctx, drag->window, drag->id);
    if (drag->read_fd >= 0) close(drag->read_fd);
    free(drag->uris);
    *drag = (WlFileExport){0};
}

static void release_file_export_resource(WlClient *c, WlObjKind kind, uint32_t id) {
    WlFileExport *drag = &c->comp->file_export;
    if (drag->client == c &&
        ((kind == OBJ_SURFACE && drag->origin == id) || (kind == OBJ_DATA_SOURCE && drag->source == id) ||
         (kind == OBJ_DATA_DEVICE && drag->device == id))) {
        // The resource may still be in the table during client teardown.
        if (kind == OBJ_DATA_SOURCE) drag->source = 0;
        finish_file_export(c->comp, 0, 1);
    }
}

static void start_file_export(WlClient *c, uint32_t device, uint32_t source_id, uint32_t origin_id,
                              uint32_t icon_id, uint32_t serial) {
    WaylandCompositor *comp = c->comp;
    WlSurface *origin = find_surface(c, origin_id);
    WlSurface *root = surface_root(origin);
    WlObject *source_obj = obj_find(c, source_id);
    WlDataSource *source = source_obj && source_obj->kind == OBJ_DATA_SOURCE ? source_obj->data : NULL;
    if (!root || !root->has_window || comp->pointer_client != c || c->pointer_focus_surface != origin_id ||
        !(c->pointer_buttons & 1) || !serial || serial != c->pointer_left_serial ||
        !source || source->selected || source->drag_used) return;

    if (icon_id) {
        WlSurface *icon = find_surface(c, icon_id);
        if (!icon || icon->is_xdg || icon->is_cursor || icon->is_subsurface || icon->has_window) {
            xdg_error(c, device, 0, "Drag icon already has a conflicting surface role");
            return;
        }
        icon->is_drag_icon = 1;
    }

    source->drag_used = 1;
    int has_uris = 0;
    for (size_t i = 0; i < source->mime_count; ++i)
        if (!strcmp(source->mimes[i], file_uri_mime)) has_uris = 1;
    int fd = -1;
    char *uris = NULL;
    if (!comp->file_export.id && !comp->file_drag.id && comp->hal.win_begin_file_export &&
        has_uris && (!source->actions_set || (source->actions & DND_COPY))) {
        uris = malloc(HOST_FILE_URI_LIST_MAX_BYTES + 1u);
        if (uris) fd = request_source_data(c, source_id, file_uri_mime);
    }
    if (fd < 0) {
        free(uris);
        WlMsg msg;
        msg_begin(&msg, source_id, 2); // cancelled
        client_send(c, &msg);
        return;
    }
    comp->file_export = (WlFileExport){.id = ++comp->next_file_export, .client = c, .window = root->win_id,
                                       .device = device, .origin = origin_id, .source = source_id,
                                       .started = now_ms(), .read_fd = fd, .uris = uris};
}

static void read_file_export_uris(WaylandCompositor *comp) {
    WlFileExport *drag = &comp->file_export;
    if (!drag->id || drag->phase != EXPORT_READING) return;
    size_t limit = HOST_FILE_URI_LIST_MAX_BYTES + 1u;
    ssize_t n = read(drag->read_fd, drag->uris + drag->length, limit - drag->length);
    if (n > 0) {
        drag->length += (size_t)n;
        if (drag->length == limit) finish_file_export(comp, 0, 0);
    } else if (n == 0) {
        if (!drag->length || memchr(drag->uris, 0, drag->length)) {
            finish_file_export(comp, 0, 0);
            return;
        }
        close(drag->read_fd);
        drag->read_fd = -1;
        drag->uris[drag->length] = 0;
        drag->phase = EXPORT_STARTING;
        comp->hal.win_begin_file_export(comp->hal.ctx, drag->window, drag->id, drag->uris);
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        finish_file_export(comp, 0, 0);
    }
}

static void handle_file_export_status(WaylandCompositor *comp, const HostEvent *ev) {
    WlFileExport *drag = &comp->file_export;
    if (!drag->id || drag->id != ev->drag.id || drag->window != ev->win_id) return;
    WlObject *source = file_export_source(drag);
    if (!source) {
        finish_file_export(comp, 0, 1);
        return;
    }
    switch ((HostFileExportStatus)ev->u1) {
    case HOST_FILE_EXPORT_STARTED:
        if (drag->phase != EXPORT_STARTING) break;
        drag->phase = EXPORT_DRAGGING;
        if (comp->pointer_client == drag->client) pointer_leave(drag->client);
        drag->client->pointer_buttons = 0;
        drag->client->pointer_left_serial = 0;
        WlMsg msg;
        msg_begin(&msg, drag->source, 0); // target
        msg_str(&msg, file_uri_mime);
        client_send(drag->client, &msg);
        if (source->version >= 3) {
            msg_begin(&msg, drag->source, 5); // action
            msg_u32(&msg, DND_COPY);
            client_send(drag->client, &msg);
        }
        client_flush(drag->client);
        break;
    case HOST_FILE_EXPORT_DROPPED:
        if (drag->phase != EXPORT_DRAGGING) break;
        drag->phase = EXPORT_DROPPED;
        if (source->version >= 3) {
            send_file_export_result(drag, 3); // dnd_drop_performed
            client_flush(drag->client);
        }
        break;
    case HOST_FILE_EXPORT_FINISHED:
        finish_file_export(comp, drag->phase == EXPORT_DROPPED, 0);
        break;
    case HOST_FILE_EXPORT_CANCELLED:
        finish_file_export(comp, 0, 0);
        break;
    }
}

// ============================================================================
// Request Dispatcher
// ============================================================================

static WlTextInput *active_text_input(WlClient *c) {
    for (size_t i = 0; i < c->text_input_count; ++i) {
        WlObject *obj = obj_find(c, c->text_input_ids[i]);
        WlTextInput *ti = obj && obj->kind == OBJ_TEXT_INPUT_V3 ? obj->data : NULL;
        if (ti && ti->session) return ti;
    }
    return NULL;
}

static void publish_text_input(WlClient *c, WlTextInput *ti) {
    HostDisplayHal *hal = &c->comp->hal;
    WlSurface *surface = find_surface(c, ti->focused_surface);
    if (!surface || !surface->has_window || !hal->win_set_text_input) return;
    HostTextInputState state = {.session = ti->session};
    if (state.session) {
        state.caret = ti->caret;
        if (ti->fresh_surrounding && ti->surrounding.present && !ti->sensitive) {
            state.surrounding = ti->surrounding.text;
            state.surrounding_revision = ti->surrounding_revision;
            state.cursor = ti->surrounding.cursor;
            state.anchor = ti->surrounding.anchor;
        }
    }
    hal->win_set_text_input(hal->ctx, surface->win_id, state);
}

static void clear_pending_text_input(WlTextInput *ti) {
    ti->pending_surrounding.present = 0;
    ti->pending_caret_set = 0;
    ti->pending_content_type = 0;
    ti->pending_external_change = 0;
}

static void reset_text_input(WlClient *c, WlTextInput *ti) {
    int was_active = ti->session != 0;
    ti->session = 0;
    ti->surrounding.present = 0;
    ti->fresh_surrounding = 0;
    ti->preedit[0] = '\0';
    ti->sensitive = 0;
    ti->caret = (HostSurfaceRect){0};
    ti->pending_mode = TEXT_INPUT_KEEP;
    clear_pending_text_input(ti);
    if (was_active) publish_text_input(c, ti);
}

static int utf8_boundary(const char *text, size_t size, uint32_t index) {
    return index <= size && (index == size || ((uint8_t)text[index] & 0xc0) != 0x80);
}

static void read_surrounding_text(WlReader *r, WlSurroundingText *surrounding) {
    uint32_t length;
    if (rd_u32(r, &length) || !length || length > sizeof(surrounding->text) ||
        (size_t)(r->end - r->p) < align4(length)) return;
    const char *text = (const char *)r->p;
    r->p += align4(length);
    size_t size = length - 1;
    uint32_t cursor, anchor;
    if (text[size] || memchr(text, 0, size) || rd_u32(r, &cursor) || rd_u32(r, &anchor) ||
        !utf8_boundary(text, size, cursor) || !utf8_boundary(text, size, anchor)) return;
    memcpy(surrounding->text, text, length);
    surrounding->cursor = cursor;
    surrounding->anchor = anchor;
    surrounding->present = 1;
}

static void send_text_input_done(WlClient *c, WlTextInput *ti) {
    WlMsg msg;
    msg_begin(&msg, ti->obj_id, 5); // done
    msg_u32(&msg, ti->commit_serial);
    client_send(c, &msg);
}

static void send_text_preedit(WlClient *c, WlTextInput *ti) {
    int marked = ti->preedit[0] != '\0';
    WlMsg msg;
    msg_begin(&msg, ti->obj_id, 2); // preedit_string
    msg_str(&msg, marked ? ti->preedit : NULL);
    msg_i32(&msg, marked ? ti->preedit_begin : 0);
    msg_i32(&msg, marked ? ti->preedit_end : 0);
    client_send(c, &msg);
}

static void send_text_edit(WlClient *c, WlTextInput *ti, HostTextEdit edit) {
    WlMsg msg;
    if (edit.delete_before || edit.delete_after) {
        msg_begin(&msg, ti->obj_id, 4); // delete_surrounding_text
        msg_u32(&msg, edit.delete_before);
        msg_u32(&msg, edit.delete_after);
        client_send(c, &msg);
    }
    if (edit.commit) {
        msg_begin(&msg, ti->obj_id, 3); // commit_string
        msg_str(&msg, edit.text);
        client_send(c, &msg);
        ti->fresh_surrounding = 0;
    }
    const char *preedit = !edit.commit && edit.text ? edit.text : "";
    memcpy(ti->preedit, preedit, strlen(preedit) + 1);
    ti->preedit_begin = edit.cursor_begin;
    ti->preedit_end = edit.cursor_end;
    send_text_preedit(c, ti);
    send_text_input_done(c, ti);
}

static void commit_text_input(WlClient *c, WlTextInput *ti) {
    ti->commit_serial++;
    if (!ti->focused_surface) {
        reset_text_input(c, ti);
        return;
    }
    if (ti->pending_mode == TEXT_INPUT_DISABLE) {
        reset_text_input(c, ti);
        send_text_input_done(c, ti);
        return;
    }
    if (ti->pending_mode == TEXT_INPUT_ENABLE) {
        WlTextInput *old = active_text_input(c);
        if (old && old != ti) reset_text_input(c, old);
        ti->session = ++c->comp->next_text_input_session;
        ti->surrounding.present = ti->fresh_surrounding = ti->sensitive = 0;
        ti->preedit[0] = '\0';
        ti->caret = (HostSurfaceRect){0};
    }
    ti->pending_mode = TEXT_INPUT_KEEP;
    int sent_done = 0;
    if (ti->session) {
        if (ti->pending_content_type) ti->sensitive = ti->pending_sensitive;
        if (ti->pending_caret_set) ti->caret = ti->pending_caret;
        WlSurroundingText *next = &ti->pending_surrounding;
        if (ti->sensitive) {
            ti->surrounding.present = ti->fresh_surrounding = 0;
        } else if (next->present) {
            WlSurroundingText *previous = &ti->surrounding;
            int changed = !previous->present || previous->cursor != next->cursor ||
                previous->anchor != next->anchor || strcmp(previous->text, next->text);
            if (changed || !ti->fresh_surrounding) ++ti->surrounding_revision;
            if (changed && ti->pending_external_change && ti->preedit[0]) {
                send_text_edit(c, ti, (HostTextEdit){0});
                sent_done = 1;
                ti->session = ++c->comp->next_text_input_session;
            }
            ti->surrounding = *next;
            ti->fresh_surrounding = 1;
        }
        publish_text_input(c, ti);
    }
    clear_pending_text_input(ti);
    // Acknowledging state-only commits also lets clients release their next pending state update.
    if (!sent_done) {
        // done consumes the pending preedit on the client, even on state-only acknowledgements.
        if (ti->preedit[0]) send_text_preedit(c, ti);
        send_text_input_done(c, ti);
    }
}

static void handle_request(WlClient *c, uint32_t obj_id, uint16_t opcode, const uint8_t *payload, size_t len) {
    WlObject *o = obj_find(c, obj_id);
    if (!o) {
        if (wl_debug_enabled())
            fprintf(stderr, "[wl] UNKNOWN obj=%u op=%u len=%zu\n", obj_id, opcode, len);
        return;
    }
    if (wl_debug_enabled() && o->kind != OBJ_DISPLAY && o->kind != OBJ_REGISTRY)
        fprintf(stderr, "[wl] req fd=%d obj=%u kind=%d op=%u len=%zu\n", c->fd, obj_id, (int)o->kind, opcode, len);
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
            } else if (name == GLOBAL_POINTER_GESTURES && ver == 1 &&
                       !strcmp(iface, "zwp_pointer_gestures_v1")) {
                obj_add(c, new_id, OBJ_POINTER_GESTURES, ver, NULL);
            } else if (!strcmp(iface, "wl_output") && ver >= 1 && ver <= 4) {
                WlObject *resource = obj_add(c, new_id, OBJ_OUTPUT, ver, NULL);
                const WlOutput *output = output_by_name(c->comp, name);
                if (resource && output) {
                    resource->aux_id = name;
                    send_output_info(c, resource, output, 1);
                    for (size_t i = 0; i < c->object_count; ++i) {
                        WlObject *o = &c->objects[i];
                        WlSurface *s = o->kind == OBJ_SURFACE ? o->data : NULL;
                        if (s && surface_on_output(s, name)) send_surface_output(c, s, new_id, 1);
                    }
                }
            } else if (name == GLOBAL_XDG_OUTPUT && ver >= 1 && ver <= 3 &&
                       !strcmp(iface, "zxdg_output_manager_v1")) {
                obj_add(c, new_id, OBJ_XDG_OUTPUT_MGR, ver, NULL);
            } else if (name == GLOBAL_VMIA_IOSURFACE && ver == 1 && c->comp->hal.take_native_surface &&
                       !strcmp(iface, "vmia_iosurface_v1")) {
                obj_add(c, new_id, OBJ_VMIA_IOSURFACE, ver, NULL);
            } else if (name == GLOBAL_VMIA_GPU_LIFECYCLE && ver == 1 && c->comp->gpu_lifecycle_enabled &&
                       !c->gpu_lifecycle_id && !strcmp(iface, "vmia_gpu_lifecycle_v1")) {
                if (obj_add(c, new_id, OBJ_VMIA_GPU_LIFECYCLE, ver, NULL)) c->gpu_lifecycle_id = new_id;
            } else if (!strcmp(iface, "wl_subcompositor")) {
                obj_add(c, new_id, OBJ_SUBCOMPOSITOR, ver, NULL);
            } else if (!strcmp(iface, "wl_data_device_manager")) {
                obj_add(c, new_id, OBJ_DATA_MGR, ver, NULL);
            } else if (!strcmp(iface, "zxdg_decoration_manager_v1")) {
                obj_add(c, new_id, OBJ_DECORATION_MGR, ver, NULL);
            } else if (name == GLOBAL_XDG_DIALOG && ver == 1 && c->comp->hal.win_set_parent &&
                       !strcmp(iface, "xdg_wm_dialog_v1")) {
                obj_add(c, new_id, OBJ_XDG_DIALOG_MGR, ver, NULL);
            } else if (!strcmp(iface, "wp_viewporter")) {
                obj_add(c, new_id, OBJ_VIEWPORTER, ver, NULL);
            } else if (!strcmp(iface, "zwp_text_input_manager_v3")) {
                obj_add(c, new_id, OBJ_TEXT_INPUT_MGR_V3, ver, NULL);
            } else if (name == GLOBAL_WINDOW_CONTROLS && ver == 1 && c->comp->window_controls_area.width &&
                       !strcmp(iface, "vmia_toplevel_controls_manager_v1")) {
                obj_add(c, new_id, OBJ_WINDOW_CONTROLS_MGR, 1, NULL);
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
                    obj_add(c, sid, OBJ_SURFACE, o->version, s);
                }
            }
        } else if (opcode == 1) { // create_region(new_id)
            uint32_t rid;
            if (rd_u32(&r, &rid) == 0) {
                WlRegion *region = calloc(1, sizeof(*region));
                if (!region) { c->dead = 1; break; }
                if (!obj_add(c, rid, OBJ_REGION, 1, region)) region_destroy(region);
            }
        }
        break;

    case OBJ_REGION:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if ((opcode == 1 || opcode == 2) && o->data) { // add/subtract
            WlRegionOp op = {.add = opcode == 1};
            if (rd_i32(&r, &op.rect.x) == 0 && rd_i32(&r, &op.rect.y) == 0 &&
                rd_i32(&r, &op.rect.width) == 0 && rd_i32(&r, &op.rect.height) == 0 &&
                op.rect.width > 0 && op.rect.height > 0 && region_append(o->data, op) < 0)
                c->dead = 1;
        }
        break;

    case OBJ_SHM:
        if (opcode == 0) { // create_pool(new_id, fd, int size)
            uint32_t pid;
            int32_t size;
            int fd = client_pop_fd(c);
            if (wl_debug_enabled())
                fprintf(stderr, "[wl] create_pool id=%u fd=%d size=%d\n",
                        (r.end - r.p >= 4) ? *(const uint32_t *)r.p : 0u, fd,
                        (r.end - r.p >= 8) ? *(const int32_t *)(r.p + 4) : -1);
            if (rd_u32(&r, &pid) || rd_i32(&r, &size) || fd < 0 || size <= 0) {
                if (fd >= 0) close(fd);
                break;
            }
            WlShmMapping *mapping = shm_mapping_create(fd, (size_t)size);
            if (!mapping) { close(fd); break; }
            WlShmPool *pool = calloc(1, sizeof(*pool));
            if (!pool) { shm_mapping_unref(mapping); close(fd); break; }
            pool->fd = fd;
            pool->mapping = mapping;
            pool->refcount = 1;
            if (!obj_add(c, pid, OBJ_SHM_POOL, 1, pool)) shm_pool_unref(pool);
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
            if (!obj_add(c, bid, OBJ_BUFFER, 1, buf)) free_buffer(buf);
        } else if (opcode == 1) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 2) { // resize(int size)
            int32_t new_size;
            if (rd_i32(&r, &new_size) == 0 && pool && new_size > 0 && (size_t)new_size > pool->mapping->size) {
                WlShmMapping *mapping = shm_mapping_create(pool->fd, (size_t)new_size);
                if (mapping) {
                    shm_mapping_unref(pool->mapping);
                    pool->mapping = mapping;
                }
            }
        }
        break;
    }

    case OBJ_VMIA_GPU_LIFECYCLE:
        if (opcode == 0) {
            complete_gpu_prepare(c, c->gpu_ticket, 0);
            c->gpu_lifecycle_id = 0;
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) {
            uint32_t ticket, success;
            if (!rd_u32(&r, &ticket) && !rd_u32(&r, &success) && success <= 1)
                complete_gpu_prepare(c, ticket, (int)success);
        }
        break;

    case OBJ_VMIA_IOSURFACE:
        if (opcode == 0) { // create_buffer(new_id, token_hi, token_lo)
            uint32_t id, high, low;
            HostDisplayHal *hal = &c->comp->hal;
            HostNativeSurface native = {0};
            if (rd_u32(&r, &id) || rd_u32(&r, &high) || rd_u32(&r, &low) || !(high || low)) {
                c->dead = 1;
                break;
            }
            // A renderer can disappear after publishing a token. Keep a buffer
            // object for client cleanup and discard the expired frame on commit.
            if (hal->take_native_surface(hal->ctx, (uint64_t)high << 32 | low, &native))
                native = (HostNativeSurface){0};
            WlBuffer *buffer = calloc(1, sizeof(*buffer));
            if (!buffer) {
                if (native.surface) hal->release_native_surface(native.surface);
                c->dead = 1;
                break;
            }
            *buffer = (WlBuffer){.native_surface = native.surface, .release_native_surface = hal->release_native_surface,
                                 .width = native.width, .height = native.height, .format = !native.has_alpha,
                                 .obj_id = id};
            if (!obj_add(c, id, OBJ_BUFFER, 1, buffer)) free_buffer(buffer);
        }
        break;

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
                s->pending_attach_x = x;
                s->pending_attach_y = y;
                s->has_pending_buffer = 1;
            }
        } else if (opcode == 3) { // frame(new_id callback)
            uint32_t cb;
            if (rd_u32(&r, &cb) == 0) {
                if (!obj_add(c, cb, OBJ_CALLBACK, 1, NULL)) break;
                if (s->subsurface) add_subsurface_callback(c, s->subsurface, cb);
                else {
                    if (s->pending_frame_cb) send_callback_done(c, s->pending_frame_cb, now_ms());
                    s->pending_frame_cb = cb;
                    s->cursor_frame_committed = 0;
                }
            }
        } else if (opcode == 5) { // set_input_region(region)
            uint32_t rid;
            if (rd_u32(&r, &rid) == 0) {
                WlRegion *region = NULL;
                if (rid) {
                    WlObject *ro = obj_find(c, rid);
                    if (!ro || ro->kind != OBJ_REGION || !ro->data) break;
                    region = region_snapshot(ro->data);
                    if (!region) { c->dead = 1; break; }
                }
                region_destroy(s->pending_input_region);
                s->pending_input_region = region;
                s->input_region_pending = 1;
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
            if (rd_u32(&r, &pid) == 0) {
                WlPositioner *positioner = calloc(1, sizeof(*positioner));
                if (!positioner) { c->dead = 1; break; }
                if (!obj_add(c, pid, OBJ_XDG_POSITIONER, o->version, positioner)) free(positioner);
            }
        } else if (opcode == 2) { // get_xdg_surface(new_id, surface)
            uint32_t xid, sid;
            if (rd_u32(&r, &xid) == 0 && rd_u32(&r, &sid) == 0) {
                WlSurface *surface = find_surface(c, sid);
                if (surface && (surface->is_subsurface || surface->is_cursor || surface->is_drag_icon)) {
                    xdg_error(c, obj_id, 0, "Surface already has a conflicting role");
                    break;
                }
                WlObject *xo = obj_add(c, xid, OBJ_XDG_SURFACE, o->version, NULL);
                if (xo) xo->aux_id = sid;
                WlObject *so = obj_find(c, sid);
                if (so && so->kind == OBJ_SURFACE && so->data) {
                    WlSurface *s = so->data;
                    s->is_xdg = 1;
                    s->xdg_surface_id = xid;
                    s->xdg_wm_base_id = obj_id;
                }
            }
        } else if (opcode == 3) { // pong(serial)
            uint32_t serial;
            if (rd_u32(&r, &serial) == 0) resize_probe_pong(c, obj_id, serial, now_ms());
        }
        break;

    case OBJ_XDG_POSITIONER: {
        WlPositioner *p = o->data;
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // set_size
            if (!rd_i32(&r, &p->width) && !rd_i32(&r, &p->height) &&
                (p->width <= 0 || p->height <= 0))
                xdg_error(c, obj_id, 0, "Invalid positioner size");
        } else if (opcode == 2) { // set_anchor_rect
            HostSurfaceRect *a = &p->anchor_rect;
            if (!rd_i32(&r, &a->x) && !rd_i32(&r, &a->y) &&
                !rd_i32(&r, &a->width) && !rd_i32(&r, &a->height) &&
                (a->width < 0 || a->height < 0))
                xdg_error(c, obj_id, 0, "Invalid positioner anchor rectangle");
        } else if (opcode == 3 || opcode == 4) { // set_anchor / set_gravity
            uint32_t *direction = opcode == 3 ? &p->anchor : &p->gravity;
            if (!rd_u32(&r, direction) && *direction > 8)
                xdg_error(c, obj_id, 0, "Invalid positioner direction");
        } else if (opcode == 5) { // set_constraint_adjustment
            rd_u32(&r, &p->adjustment);
        } else if (opcode == 6) { // set_offset
            if (!rd_i32(&r, &p->offset_x)) rd_i32(&r, &p->offset_y);
        } else if (opcode == 7) { // set_reactive
            p->reactive = 1;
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
                if (s) s->xdg_toplevel_id = tid;
            }
        } else if (opcode == 2) { // get_popup(new_id, parent, positioner)
            uint32_t pid, parent, pos;
            if (s && !rd_u32(&r, &pid) && !rd_u32(&r, &parent) && !rd_u32(&r, &pos)) {
                WlObject *parent_xdg = obj_find(c, parent);
                WlSurface *p = parent_xdg && parent_xdg->kind == OBJ_XDG_SURFACE
                             ? find_surface(c, parent_xdg->aux_id) : NULL;
                const WlPositioner *rules = find_positioner(c, pos);
                if (s->xdg_toplevel_id || s->is_popup) {
                    xdg_error(c, obj_id, 2, "xdg_surface already has a role");
                    break;
                }
                if (!p || p == s || (!p->xdg_toplevel_id && !p->xdg_popup_id)) {
                    xdg_error(c, s->xdg_wm_base_id, 3, "Invalid popup parent");
                    break;
                }
                if (!rules) {
                    xdg_error(c, s->xdg_wm_base_id, 5, "Incomplete popup positioner");
                    break;
                }
                WlPopup *popup = calloc(1, sizeof(*popup));
                if (!popup) { c->dead = 1; break; }
                WlObject *po = obj_add(c, pid, OBJ_XDG_POPUP, o->version, NULL);
                if (!po) { free(popup); break; }
                po->aux_id = sid;
                s->parent_surface_id = p->obj_id;
                s->xdg_popup_id = pid;
                s->is_popup = 1;
                s->popup = popup;
                popup->positioner = *rules;
                if (p->popup && p->popup->dismissed) dismiss_popup(c, s);
            }
        } else if (opcode == 3) { // set_window_geometry(x, y, w, h)
            int32_t gx, gy, gw, gh;
            if (rd_i32(&r, &gx) == 0 && rd_i32(&r, &gy) == 0 &&
                rd_i32(&r, &gw) == 0 && rd_i32(&r, &gh) == 0 && s && gw > 0 && gh > 0) {
                s->pending_window_geometry = (HostSurfaceRect){gx, gy, gw, gh};
            }
        } else if (opcode == 4) { // ack_configure(serial)
            uint32_t serial;
            if (s && rd_u32(&r, &serial) == 0) {
                if (s->popup && !s->popup->dismissed && !ack_popup(s->popup, serial)) {
                    xdg_error(c, obj_id, 4, "Unknown popup configure serial");
                    break;
                }
                ack_decoration(s, serial);
                s->acked_configure = serial;
                uint64_t stamp = resize_trace_stamp(s);
                if (stamp) {
                    if (c->comp->resize_trace.emit)
                        c->comp->resize_trace.emit(c->comp->resize_trace.ctx, (HostResizeEvent){
                            .stamp_us = stamp, .window = s->win_id, .serial = serial, .stage = HOST_RESIZE_ACK});
                    if (c->comp->trace_resize)
                        fprintf(stderr, "resize_trace stage=ack window=%u serial=%u stamp_us=%" PRIu64 "\n",
                                s->win_id, serial, stamp);
                }
                if (s->resize.phase == RESIZE_WAIT_ACK && (int32_t)(serial - s->resize.serial) >= 0)
                    s->resize.phase = RESIZE_WAIT_COMMIT;
            }
        }
        break;
    }

    case OBJ_XDG_TOPLEVEL: {
        WlSurface *s = find_toplevel(c, obj_id);
        if (opcode == 0) { // destroy
            if (s) {
                dismiss_child_popups(c, s->obj_id);
                unmap_window(c, s);
                s->xdg_toplevel_id = 0;
                s->toplevel_parent_id = s->dialog_id = 0;
                s->dialog_modal = 0;
                s->fullscreen = s->fullscreen_on_map = 0;
                s->fullscreen_output = 0;
                s->xdg_configured = 0;
                s->resize = (WlLiveResize){0};
                s->resize_trace_since_us = 0;
                s->acked_configure = 0;
                s->resize_final_us = 0;
                s->size_limits = (HostWindowSizeLimits){0};
                s->pending_size_limits = s->size_limits;
            }
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1 && s) { // set_parent(xdg_toplevel)
            uint32_t parent_id;
            if (rd_u32(&r, &parent_id)) break;
            WlSurface *parent = find_toplevel(c, parent_id);
            WlSurface *ancestor = parent;
            while (ancestor && ancestor != s) ancestor = find_surface(c, ancestor->toplevel_parent_id);
            if (ancestor == s || (parent_id && !parent)) {
                xdg_error(c, obj_id, 1, "Invalid toplevel parent");
                break;
            }
            uint32_t mapped_parent = parent && parent->has_window ? parent->obj_id : 0;
            if (mapped_parent != s->toplevel_parent_id) {
                s->toplevel_parent_id = mapped_parent;
                update_toplevel_parent(c, s);
            }
        } else if (opcode == 2) { // set_title(string)
            char title[256];
            if (rd_str(&r, title, sizeof(title)) == 0 && s) {
                snprintf(s->title, sizeof(s->title), "%s", title);
                if (s->has_window && c->comp->hal.win_set_title)
                    c->comp->hal.win_set_title(c->comp->hal.ctx, s->win_id, s->title);
            }
        } else if (opcode == 5) { // move(seat, serial)
            if (s && s->has_window && !s->fullscreen && c->comp->hal.win_begin_move)
                c->comp->hal.win_begin_move(c->comp->hal.ctx, s->win_id);
        } else if (opcode == 6) { // resize(seat, serial, edges)
            uint32_t seat_id, serial, edges;
            if (rd_u32(&r, &seat_id) == 0 && rd_u32(&r, &serial) == 0 && rd_u32(&r, &edges) == 0) {
                if (s && s->has_window && !s->fullscreen && edges != 0 && c->comp->hal.win_begin_resize)
                    c->comp->hal.win_begin_resize(c->comp->hal.ctx, s->win_id, edges);
            }
        } else if (opcode == 7 || opcode == 8) { // set_max_size / set_min_size
            int32_t width, height;
            if (s && rd_i32(&r, &width) == 0 && rd_i32(&r, &height) == 0) {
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
        } else if ((opcode == 9 || opcode == 10) && s && s->has_window) { // set/unset_maximized
            if (s->fullscreen) send_host_resize(c, s, 0, 0);
            else if (c->comp->hal.win_set_maximized) {
                s->maximized = opcode == 9;
                c->comp->hal.win_set_maximized(c->comp->hal.ctx, s->win_id, s->maximized);
            }
        } else if ((opcode == 11 || opcode == 12) && s) { // set/unset_fullscreen
            uint32_t output_id = 0;
            if (opcode == 11 && rd_u32(&r, &output_id)) break;
            WlObject *bound = obj_find(c, output_id);
            const WlOutput *output = bound && bound->kind == OBJ_OUTPUT ? output_by_name(c->comp, bound->aux_id) : NULL;
            if (s->has_window && c->comp->hal.win_set_fullscreen) {
                c->comp->hal.win_set_fullscreen(c->comp->hal.ctx, s->win_id, opcode == 11, output ? output->display.id : 0);
            } else {
                s->fullscreen_on_map = opcode == 11;
                s->fullscreen_output = output ? output->name : 0;
                if (s->xdg_configured) send_xdg_configure(c, s, 0, 0, 1, s->maximized, 0);
            }
        } else if (opcode == 13) { // set_minimized()
            if (s && s->has_window && c->comp->hal.win_minimize)
                c->comp->hal.win_minimize(c->comp->hal.ctx, s->win_id);
        }
        break;
    }

    case OBJ_XDG_DIALOG_MGR:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_xdg_dialog(new_id, toplevel)
            uint32_t id, toplevel_id;
            if (rd_u32(&r, &id) || rd_u32(&r, &toplevel_id)) break;
            WlSurface *s = find_toplevel(c, toplevel_id);
            if (!s) break;
            if (s->dialog_id) {
                xdg_error(c, obj_id, 0, "Toplevel already has an xdg_dialog_v1 object");
                break;
            }
            WlObject *dialog = obj_add(c, id, OBJ_XDG_DIALOG, 1, NULL);
            if (dialog) {
                dialog->aux_id = s->obj_id;
                s->dialog_id = id;
            }
        }
        break;

    case OBJ_XDG_DIALOG: {
        WlSurface *s = find_surface(c, o->aux_id);
        if (s && s->dialog_id == obj_id && opcode <= 2) {
            int modal = opcode == 1;
            if (opcode == 0) s->dialog_id = 0;
            if (s->dialog_modal != modal) {
                s->dialog_modal = modal;
                update_toplevel_parent(c, s);
            }
        }
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;
    }

    case OBJ_XDG_POPUP: {
        uint32_t sid = o->aux_id;
        WlObject *so = obj_find(c, sid);
        WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (opcode == 0) { // destroy
            if (s && s->popup) {
                dismiss_child_popups(c, s->obj_id);
                unmap_window(c, s);
                s->xdg_popup_id = 0;
                s->parent_surface_id = 0;
                free_popup(s->popup);
                s->popup = NULL;
            }
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1 && s && s->popup) { // grab
            uint32_t seat_id, serial;
            if (rd_u32(&r, &seat_id) || rd_u32(&r, &serial)) break;
            WlObject *seat = obj_find(c, seat_id);
            WlSurface *parent = find_surface(c, s->parent_surface_id);
            if (s->has_window || (parent && parent->popup && !parent->popup->grabbed)) {
                xdg_error(c, obj_id, 0, "Invalid popup grab");
            } else if (!seat || seat->kind != OBJ_SEAT || !parent ||
                       !valid_popup_grab_serial(c, parent, serial)) {
                dismiss_popup(c, s);
            } else if (!s->popup->dismissed) {
                s->popup->grabbed = 1;
                s->popup->grab_serial = serial;
                if (parent->popup && parent->popup->dismissed) dismiss_popup(c, s);
            }
        } else if (opcode == 2 && o->version >= 3 && s && s->popup && s->has_window) { // reposition
            uint32_t pos, token;
            if (rd_u32(&r, &pos) || rd_u32(&r, &token)) break;
            const WlPositioner *rules = find_positioner(c, pos);
            if (!rules) {
                xdg_error(c, s->xdg_wm_base_id, 5, "Incomplete popup positioner");
                break;
            }
            s->popup->positioner = *rules;
            configure_popup(c, s, &token);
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
                rd_i32(&r, &hx) == 0 && rd_i32(&r, &hy) == 0)
                set_pointer_cursor(c, obj_id, serial, sid, hx, hy);
        } else if (opcode == 1) { // release
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_POINTER_GESTURES:
        if (opcode <= 1) { // get_swipe_gesture / get_pinch_gesture
            uint32_t id, pointer_id;
            if (rd_u32(&r, &id) || rd_u32(&r, &pointer_id)) break;
            WlObject *pointer = obj_find(c, pointer_id);
            if (!pointer || pointer->kind != OBJ_POINTER || !id || obj_find(c, id)) {
                xdg_error(c, obj_id, 0, "invalid pointer gesture object");
                break;
            }
            // Clients may subscribe to swipe too. The host only produces pinch.
            WlObject *gesture = obj_add(c, id, opcode == 1 ? OBJ_POINTER_PINCH : OBJ_POINTER_SWIPE, 1, NULL);
            if (gesture) gesture->related_id = pointer_id;
            else xdg_error(c, obj_id, 2, "cannot allocate pointer gesture object");
        }
        break;

    case OBJ_POINTER_SWIPE:
    case OBJ_POINTER_PINCH:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_KEYBOARD:
    case OBJ_TOUCH:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_OUTPUT:
        if (opcode == 0 && o->version >= 3) { // release
            for (size_t i = 0; i < c->object_count; ++i) {
                WlObject *resource = &c->objects[i];
                if (resource->kind == OBJ_XDG_OUTPUT && resource->related_id == obj_id) resource->related_id = 0;
            }
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_XDG_OUTPUT_MGR:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_xdg_output
            uint32_t id, output_id;
            if (rd_u32(&r, &id) || rd_u32(&r, &output_id)) break;
            WlObject *base = obj_find(c, output_id);
            if (!base || base->kind != OBJ_OUTPUT) break;
            WlObject *resource = obj_add(c, id, OBJ_XDG_OUTPUT, o->version, NULL);
            if (!resource) break;
            resource->aux_id = base->aux_id;
            resource->related_id = output_id;
            const WlOutput *output = output_by_name(c->comp, resource->aux_id);
            if (output) {
                send_xdg_output_info(c, resource, output, 1);
                if (resource->version >= 3) output_done(c, base);
            }
        }
        break;

    case OBJ_XDG_OUTPUT:
        if (opcode == 0) obj_remove(c, obj_id, 1);
        break;

    case OBJ_SUBCOMPOSITOR:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_subsurface(new_id, surface, parent)
            uint32_t sub_id, sid, pid;
            if (rd_u32(&r, &sub_id) == 0 && rd_u32(&r, &sid) == 0 && rd_u32(&r, &pid) == 0) {
                WlSurface *child = find_surface(c, sid), *parent = find_surface(c, pid);
                if (!child || child->subsurface || child->is_xdg || child->is_cursor || child->is_drag_icon || child->has_window) {
                    xdg_error(c, obj_id, 0, "Surface already has an incompatible role");
                    break;
                }
                WlSurface *ancestor = parent;
                while (ancestor && ancestor != child && ancestor->subsurface) ancestor = ancestor->subsurface->parent;
                if (!parent || ancestor == child) {
                    xdg_error(c, obj_id, 1, "Invalid subsurface parent");
                    break;
                }
                WlSubsurface *sub = calloc(1, sizeof(*sub));
                if (!sub) { c->dead = 1; break; }
                WlObject *subo = obj_add(c, sub_id, OBJ_SUBSURFACE, 1, NULL);
                if (!subo) { free(sub); break; }
                subo->aux_id = sid;
                sub->id = sub_id;
                sub->parent = parent;
                sub->synchronized = 1;
                sub->callback_end = &sub->callbacks;
                child->is_subsurface = 1;
                child->subsurface = sub;
                if (child->pending_frame_cb) {
                    add_subsurface_callback(c, sub, child->pending_frame_cb);
                    child->pending_frame_cb = 0;
                }
                restack_subsurface(child, NULL, 1);
            }
        }
        break;

    case OBJ_SUBSURFACE: {
        WlSurface *child = find_surface(c, o->aux_id);
        WlSubsurface *sub = child && child->subsurface && child->subsurface->id == obj_id ? child->subsurface : NULL;
        if (opcode == 0) {
            if (sub) destroy_subsurface(c, child);
            obj_remove(c, obj_id, 1);
        } else if (sub && sub->parent) {
            if (opcode == 1) { // set_position(x, y)
                int32_t x, y;
                if (!rd_i32(&r, &x) && !rd_i32(&r, &y)) {
                    sub->placement[SUB_PENDING].x = x;
                    sub->placement[SUB_PENDING].y = y;
                    sub->parent->pending_children = 1;
                }
            } else if (opcode == 2 || opcode == 3) { // place_above / place_below
                uint32_t id;
                if (rd_u32(&r, &id)) break;
                WlSurface *relative = find_surface(c, id);
                if (!relative || relative == child || (relative != sub->parent &&
                    (!relative->subsurface || relative->subsurface->parent != sub->parent))) {
                    xdg_error(c, obj_id, 0, "Subsurface stacking reference must be its parent or a sibling");
                    break;
                }
                restack_subsurface(child, relative, opcode == 2);
            } else if (opcode == 4) { // set_sync
                sub->synchronized = 1;
            } else if (opcode == 5) { // set_desync
                sub->synchronized = 0;
                if (!subsurface_is_synchronized(child)) {
                    WlSurface *root = surface_root(child);
                    flush_desynchronized_branch(c, child, root);
                    publish_subsurface_scene(c, root);
                }
            }
        }
        break;
    }

    case OBJ_DECORATION_MGR:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_toplevel_decoration(new_id, toplevel)
            uint32_t did, tid;
            if (rd_u32(&r, &did) == 0 && rd_u32(&r, &tid) == 0) {
                WlObject *to = obj_find(c, tid);
                WlObject *so = (to && to->kind == OBJ_XDG_TOPLEVEL) ? obj_find(c, to->aux_id) : NULL;
                WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
                if (s && !s->decoration_id) {
                    WlObject *dobj = obj_add(c, did, OBJ_DECORATION, 1, NULL);
                    if (dobj) {
                        dobj->aux_id = s->obj_id;
                        s->decoration_id = did;
                        s->decoration_requested = DECORATION_CLIENT;
                        if (s->xdg_configured)
                            send_xdg_configure(c, s, s->width, s->height, 1, s->maximized, 0);
                    }
                }
            }
        }
        break;

    case OBJ_DECORATION: {
        WlObject *so = obj_find(c, o->aux_id);
        WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (opcode == 0) {
            if (s) {
                clear_decoration_configures(s);
                s->decoration_id = s->decoration_sent = 0;
                s->decoration_acked = DECORATION_CLIENT;
            }
            obj_remove(c, obj_id, 1);
        } else if (s && (opcode == 1 || opcode == 2)) { // set_mode/unset_mode
            uint32_t mode = DECORATION_CLIENT;
            if (opcode == 1 && (rd_u32(&r, &mode) < 0 ||
                (mode != DECORATION_CLIENT && mode != DECORATION_SERVER))) break;
            if (mode != s->decoration_requested) {
                s->decoration_requested = mode;
                if (s->xdg_configured)
                    send_xdg_configure(c, s, s->width, s->height, 1, s->maximized, 0);
            }
        }
        break;
    }

    case OBJ_WINDOW_CONTROLS_MGR:
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1) { // get_controls(new_id, surface)
            uint32_t id, sid;
            if (rd_u32(&r, &id) != 0 || rd_u32(&r, &sid) != 0) break;
            WlObject *so = obj_find(c, sid);
            WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
            if (!s || !s->xdg_toplevel_id || s->controls_id) {
                WlMsg error;
                msg_begin(&error, 1, 0); // wl_display.error
                msg_u32(&error, obj_id);
                msg_u32(&error, s && s->controls_id ? 1 : 0);
                msg_str(&error, "expected an xdg_toplevel without a controls object");
                client_send(c, &error);
                client_flush(c);
                c->dead = 1;
                break;
            }
            WlObject *controls = obj_add(c, id, OBJ_WINDOW_CONTROLS, 1, NULL);
            if (controls) {
                controls->aux_id = sid;
                s->controls_id = id;
                configure_window_controls(c, s);
            }
        }
        break;

    case OBJ_WINDOW_CONTROLS: {
        WlObject *so = obj_find(c, o->aux_id);
        WlSurface *s = (so && so->kind == OBJ_SURFACE) ? so->data : NULL;
        if (s && s->controls_id != obj_id) s = NULL;
        if (opcode == 0) {
            if (s) s->controls_id = s->controls_serial = s->controls_offered = s->controls_acked = 0;
            obj_remove(c, obj_id, 1);
        } else if (opcode == 1 && s) { // ack_configure(serial)
            uint32_t serial;
            if (rd_u32(&r, &serial) == 0 && serial == s->controls_serial)
                s->controls_acked = 1;
        }
        break;
    }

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
            if (s) { s->vp_dst_w = 0; s->vp_dst_h = 0; }
            obj_remove(c, obj_id, 1);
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
                if (c->text_input_count == sizeof(c->text_input_ids) / sizeof(c->text_input_ids[0])) break;
                WlTextInput *ti = calloc(1, sizeof(*ti));
                if (!ti) break;
                ti->obj_id = tid;
                if (!obj_add(c, tid, OBJ_TEXT_INPUT_V3, 1, ti)) {
                    free(ti);
                    break;
                }
                c->text_input_ids[c->text_input_count++] = tid;
                if (c->keyboard_focus_surface) {
                    ti->focused_surface = c->keyboard_focus_surface;
                    WlMsg en;
                    msg_begin(&en, tid, 0); // enter
                    msg_u32(&en, ti->focused_surface);
                    client_send(c, &en);
                }
            }
        }
        break;

    case OBJ_TEXT_INPUT_V3: {
        WlTextInput *ti = o->data;
        if (!ti) break;
        if (opcode == 0) {
            obj_remove(c, obj_id, 1);
        } else if (opcode == 7) { // commit
            commit_text_input(c, ti);
        } else if (ti->focused_surface) {
            switch (opcode) {
            case 1: // enable
            case 2: // disable
                clear_pending_text_input(ti);
                ti->pending_mode = opcode == 1 ? TEXT_INPUT_ENABLE : TEXT_INPUT_DISABLE;
                break;
            case 3: // set_surrounding_text
                read_surrounding_text(&r, &ti->pending_surrounding);
                break;
            case 4: { // set_text_change_cause
                uint32_t cause;
                if (!rd_u32(&r, &cause)) ti->pending_external_change = cause == 1;
                break;
            }
            case 5: { // set_content_type
                enum { HIDDEN_TEXT = 0x40, SENSITIVE_DATA = 0x80, PASSWORD = 8, PIN = 9 };
                uint32_t hints, purpose;
                if (!rd_u32(&r, &hints) && !rd_u32(&r, &purpose)) {
                    ti->pending_content_type = 1;
                    ti->pending_sensitive = (hints & (HIDDEN_TEXT | SENSITIVE_DATA)) || purpose == PASSWORD || purpose == PIN;
                }
                break;
            }
            case 6: { // set_cursor_rectangle
                HostSurfaceRect rect;
                if (!rd_i32(&r, &rect.x) && !rd_i32(&r, &rect.y) &&
                    !rd_i32(&r, &rect.width) && !rd_i32(&r, &rect.height) && rect.width >= 0 && rect.height >= 0) {
                    ti->pending_caret = rect;
                    ti->pending_caret_set = 1;
                }
                break;
            }
            }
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
                    obj_add(c, did, OBJ_DATA_SOURCE, o->version, ds);
                }
            }
        } else if (opcode == 1) { // get_data_device(new_id, seat)
            uint32_t did, seat;
            if (rd_u32(&r, &did) == 0 && rd_u32(&r, &seat) == 0) {
                if (c->data_device_count < sizeof(c->data_device_ids) / sizeof(c->data_device_ids[0]) &&
                    obj_add(c, did, OBJ_DATA_DEVICE, o->version, NULL)) {
                    c->data_device_ids[c->data_device_count++] = did;
                    advertise_clipboard(c, did);
                }
            }
        }
        break;

    case OBJ_DATA_DEVICE:
        if (opcode == 0) { // start_drag(source, origin, icon, serial)
            uint32_t source, origin, icon, serial;
            if (!rd_u32(&r, &source) && !rd_u32(&r, &origin) && !rd_u32(&r, &icon) && !rd_u32(&r, &serial))
                start_file_export(c, obj_id, source, origin, icon, serial);
        } else if (opcode == 1) { // set_selection(object source, uint serial)
            uint32_t src_id, serial;
            if (rd_u32(&r, &src_id) == 0 && rd_u32(&r, &serial) == 0)
                select_clipboard(c, src_id);
        } else if (opcode == 2) { // release
            obj_remove(c, obj_id, 1);
        }
        break;

    case OBJ_DATA_SOURCE: {
        WlDataSource *ds = o->data;
        if (opcode == 0) { // offer(string mime_type)
            char mime[64];
            if (rd_str(&r, mime, sizeof(mime)) == 0 && ds && ds->mime_count < 16)
                snprintf(ds->mimes[ds->mime_count++], sizeof(ds->mimes[0]), "%s", mime);
        } else if (opcode == 1) { // destroy
            obj_remove(c, obj_id, 1);
        } else if (opcode == 2 && ds && o->version >= 3) { // set_actions
            uint32_t actions;
            if (!rd_u32(&r, &actions) && !(actions & ~DND_ACTIONS) && !ds->selected && !ds->drag_used && !ds->actions_set) {
                ds->actions = actions;
                ds->actions_set = 1;
            }
        }
        break;
    }

    case OBJ_DATA_OFFER: {
        WlDataOffer *offer = o->data;
        if (opcode == 1) { // receive(string mime_type, fd)
            char mime[64];
            int fd = client_pop_fd(c);
            if (fd >= 0) {
                int started = 0;
                if (offer && rd_str(&r, mime, sizeof(mime)) == 0) {
                    started = offer->drag_id ? receive_file_drag(c, obj_id, offer, mime, fd) :
                                               receive_clipboard(c, obj_id, offer, mime, fd);
                }
                if (!started) close(fd);
            }
        } else if (opcode == 2) { // destroy
            obj_remove(c, obj_id, 1);
        } else {
            handle_file_drag_offer_request(c, o, opcode, &r);
        }
        break;
    }

    default:
        break;
    }
}

// ============================================================================
// Client Socket I/O
// ============================================================================

static void client_read(WlClient *c) {
    if (c->in_len >= sizeof(c->in_buf)) { c->dead = 1; return; }
    struct iovec iov = {.iov_base = c->in_buf + c->in_len, .iov_len = sizeof(c->in_buf) - c->in_len};
    char cbuf[CMSG_SPACE(sizeof(int) * 16)];
    struct msghdr hdr = {0};
    hdr.msg_iov = &iov;
    hdr.msg_iovlen = 1;
    hdr.msg_control = cbuf;
    hdr.msg_controllen = sizeof(cbuf);

    ssize_t n = recvmsg(c->fd, &hdr, MSG_DONTWAIT);
    if (n <= 0) {
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR)) return;
        c->dead = 1;
        return;
    }
    c->in_len += (size_t)n;

    for (struct cmsghdr *cm = CMSG_FIRSTHDR(&hdr); cm; cm = CMSG_NXTHDR(&hdr, cm)) {
        if (cm->cmsg_level == SOL_SOCKET && cm->cmsg_type == SCM_RIGHTS) {
            size_t count = (cm->cmsg_len - CMSG_LEN(0)) / sizeof(int);
            const int *fds = (const int *)CMSG_DATA(cm);
            for (size_t i = 0; i < count; ++i) {
                fcntl(fds[i], F_SETFD, FD_CLOEXEC);
                if (c->in_fd_count < WL_FD_QUEUE) {
                    size_t tail = (c->in_fd_head + c->in_fd_count) % WL_FD_QUEUE;
                    c->in_fds[tail] = fds[i];
                    c->in_fd_count++;
                } else {
                    close(fds[i]);
                }
            }
        }
    }

    size_t off = 0;
    while (off + 8 <= c->in_len && !c->dead) {
        uint32_t obj_id, word1;
        memcpy(&obj_id, c->in_buf + off, 4);
        memcpy(&word1, c->in_buf + off + 4, 4);
        uint16_t opcode = (uint16_t)(word1 & 0xffffu);
        uint16_t size = (uint16_t)(word1 >> 16);
        if (size < 8 || (size & 3u)) { c->dead = 1; break; }
        if (off + size > c->in_len) break;
        uint64_t started = c->comp->resize_trace.emit ? now_us() : 0;
        WlObject *object = started ? obj_find(c, obj_id) : NULL;
        uint32_t request = object ? ((uint32_t)object->kind << 16) | opcode : opcode;
        handle_request(c, obj_id, opcode, c->in_buf + off + 8, (size_t)size - 8);
        if (started) {
            uint64_t stamp = now_us();
            if (stamp - started >= 4000)
                trace_resize_event(c->comp, HOST_RESIZE_WAYLAND_REQUEST, stamp, started, 0, 0, request);
        }
        off += size;
    }
    if (off > 0) {
        if (off < c->in_len) memmove(c->in_buf, c->in_buf + off, c->in_len - off);
        c->in_len -= off;
    }
    client_flush(c);
}

static void client_destroy(WlClient *c) {
    if (!c) return;
    c->dead = 1;
    complete_gpu_prepare(c, c->gpu_ticket, 0);
    pointer_leave(c);
    while (c->in_fd_count > 0) close(client_pop_fd(c));
    for (size_t i = 0; i < c->out_fd_count; ++i) close(c->out_fds[i].fd);
    for (size_t i = 0; i < c->object_count; ++i) obj_destroy_data(c, &c->objects[i]);
    if (c->comp->keyboard_client == c) c->comp->keyboard_client = NULL;
    if (c->fd >= 0) close(c->fd);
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

static void pointer_leave(WlClient *c) {
    if (!c->pointer_focus_surface && c->comp->pointer_client != c) return;
    end_pointer_pinch(c, 0, now_ms(), 1);
    uint32_t serial = ++c->comp->next_serial;
    for (size_t i = 0; c->pointer_focus_surface && i < c->pointer_count; ++i) {
        uint32_t id = c->pointer_ids[i];
        WlMsg m;
        msg_begin(&m, id, 1); // wl_pointer.leave
        msg_u32(&m, serial);
        msg_u32(&m, c->pointer_focus_surface);
        client_send(c, &m);
        send_pointer_frame(c, id);
    }
    c->pointer_focus_surface = 0;
    c->pointer_inside = 0;
    WaylandCompositor *comp = c->comp;
    if (comp->pointer_client == c) {
        if (comp->hal.win_set_cursor)
            comp->hal.win_set_cursor(comp->hal.ctx, comp->pointer_window, (HostPointerCursor){0});
        comp->pointer_client = NULL;
        comp->pointer_window = 0;
    }
}

static void dispatch_pointer_pinch(WlClient *c, const HostEvent *ev) {
    HostPinchPhase phase = ev->u1;
    if (phase == HOST_PINCH_END || phase == HOST_PINCH_CANCEL) {
        end_pointer_pinch(c, 0, ev->time_ms, phase == HOST_PINCH_CANCEL);
        return;
    }
    int32_t scale = 0;
    uint32_t serial = 0;
    if (phase == HOST_PINCH_BEGIN) {
        end_pointer_pinch(c, 0, ev->time_ms, 1);
        serial = ++c->comp->next_serial;
    } else if (phase == HOST_PINCH_UPDATE && ev->x >= 1.0 / 256.0 && ev->x <= INT32_MAX / 256.0) {
        scale = wl_fixed(ev->x);
    } else {
        return;
    }
    for (size_t i = 0; i < c->object_count; ++i) {
        WlObject *gesture = &c->objects[i];
        if (gesture->kind != OBJ_POINTER_PINCH || !gesture->related_id) continue;
        WlMsg m;
        if (phase == HOST_PINCH_BEGIN) {
            gesture->aux_id = 1; // This resource received begin.
            msg_begin(&m, gesture->id, 0); // begin
            msg_u32(&m, serial);
            msg_u32(&m, ev->time_ms);
            msg_u32(&m, c->pointer_focus_surface);
            msg_u32(&m, 2);
        } else {
            if (!gesture->aux_id) continue;
            msg_begin(&m, gesture->id, 1); // update
            msg_u32(&m, ev->time_ms);
            msg_i32(&m, 0); // No center displacement or rotation in host magnify events.
            msg_i32(&m, 0);
            msg_i32(&m, scale);
            msg_i32(&m, 0);
        }
        client_send(c, &m);
    }
}

static void surface_keyboard_focus(WlClient *c, WlSurface *s, int focused) {
    WaylandCompositor *comp = c->comp;
    if (focused && comp->keyboard_client) {
        WlClient *previous = comp->keyboard_client;
        if (previous != c || previous->keyboard_focus_surface != s->obj_id) {
            WlSurface *old = find_surface(previous, previous->keyboard_focus_surface);
            if (old) surface_keyboard_focus(previous, old, 0);
            if (previous != c) client_flush(previous);
        }
    }
    for (size_t i = 0; i < c->keyboard_count; ++i) {
        uint32_t kid = c->keyboard_ids[i];
        if (focused) {
            if (c->keyboard_focus_surface != s->obj_id) {
                WlMsg en;
                msg_begin(&en, kid, 1); // wl_keyboard.enter
                msg_u32(&en, ++c->comp->next_serial);
                msg_u32(&en, s->obj_id);
                msg_array(&en, NULL, 0);
                client_send(c, &en);
            }
        } else if (c->keyboard_focus_surface == s->obj_id) {
            WlMsg lv;
            msg_begin(&lv, kid, 2); // wl_keyboard.leave
            msg_u32(&lv, ++c->comp->next_serial);
            msg_u32(&lv, s->obj_id);
            client_send(c, &lv);
        }
    }
    for (size_t i = 0; i < c->text_input_count; ++i) {
        WlObject *to = obj_find(c, c->text_input_ids[i]);
        WlTextInput *ti = (to && to->kind == OBJ_TEXT_INPUT_V3) ? to->data : NULL;
        if (!ti) continue;
        if (focused) {
            if (ti->focused_surface != s->obj_id) {
                if (ti->focused_surface && obj_find(c, ti->focused_surface)) {
                    WlMsg lv;
                    msg_begin(&lv, ti->obj_id, 1); // leave
                    msg_u32(&lv, ti->focused_surface);
                    client_send(c, &lv);
                }
                reset_text_input(c, ti);
                ti->focused_surface = s->obj_id;
                WlMsg en;
                msg_begin(&en, ti->obj_id, 0); // enter
                msg_u32(&en, s->obj_id);
                client_send(c, &en);
            }
        } else if (ti->focused_surface == s->obj_id) {
            WlMsg lv;
            msg_begin(&lv, ti->obj_id, 1); // leave
            msg_u32(&lv, s->obj_id);
            client_send(c, &lv);
            reset_text_input(c, ti);
            ti->focused_surface = 0;
        }
    }
    c->keyboard_focus_surface = focused ? s->obj_id : (c->keyboard_focus_surface == s->obj_id ? 0 : c->keyboard_focus_surface);
    if (focused) comp->keyboard_client = c;
    else if (!c->keyboard_focus_surface && comp->keyboard_client == c) comp->keyboard_client = NULL;
    if (focused) advertise_focused_clipboard(comp);
}

static int32_t constrain_dimension(int32_t size, int32_t minimum, int32_t maximum) {
    if (size < minimum) return minimum;
    if (maximum && size > maximum) return maximum;
    return size;
}

static WlSurface *surface_at_pointer(WlClient *c, WlSurface *root, double *x, double *y) {
    WlSubsurfaceScene *scene = &root->scene;
    for (size_t i = scene->count; ; --i) {
        if (i == scene->root_index && surface_accepts_pointer(root, *x, *y)) return root;
        if (i == 0) return NULL;
        const HostSurfaceLayer *layer = &scene->layers[i - 1];
        WlSurface *child = find_surface(c, layer->id);
        double local_x = *x - layer->rect.x, local_y = *y - layer->rect.y;
        if (child && child->subsurface && child->subsurface->visible &&
            surface_accepts_pointer(child, local_x, local_y)) {
            *x = local_x;
            *y = local_y;
            return child;
        }
    }
}

static int enter_file_drag_target(WaylandCompositor *comp, WlClient *c, WlSurface *surface, double x, double y) {
    WlFileDrag *drag = &comp->file_drag;
    WlObject *device = c->data_device_count ? obj_find(c, c->data_device_ids[0]) : NULL;
    if (!device) return 0;
    WlDataOffer *offer = calloc(1, sizeof(*offer));
    if (!offer) return 0;
    uint32_t id = 0xff000000u + c->next_server_id++;
    *offer = (WlDataOffer){.drag_id = drag->id, .device = device->id, .enter_serial = ++comp->next_serial};
    uint32_t version = device->version;
    if (!obj_add(c, id, OBJ_DATA_OFFER, version, offer)) {
        free(offer);
        return 0;
    }
    drag->client = c;
    drag->device = offer->device;
    drag->surface = surface->obj_id;
    drag->offer = id;
    set_file_drag_status(comp, HOST_FILE_DRAG_PENDING);

    WlMsg msg;
    msg_begin(&msg, drag->device, 0); // data_offer
    msg_u32(&msg, id);
    client_send(c, &msg);
    msg_begin(&msg, id, 0); // offer
    msg_str(&msg, file_uri_mime);
    client_send(c, &msg);
    if (version >= 3) {
        msg_begin(&msg, id, 1); // source_actions
        msg_u32(&msg, DND_COPY);
        client_send(c, &msg);
    }
    msg_begin(&msg, drag->device, 1); // enter
    msg_u32(&msg, offer->enter_serial);
    msg_u32(&msg, surface->obj_id);
    msg_i32(&msg, wl_fixed(x));
    msg_i32(&msg, wl_fixed(y));
    msg_u32(&msg, id);
    client_send(c, &msg);
    return 1;
}

static WlSurface *host_file_drag_target(WaylandCompositor *comp, const HostEvent *ev, WlClient **client,
                                        double *x, double *y) {
    *x = ev->x;
    *y = ev->y;
    WlSurface *root = find_surface_by_win(comp, ev->win_id, client);
    return root ? surface_at_pointer(*client, root, x, y) : NULL;
}

static void move_file_drag(WlFileDrag *drag, double x, double y, uint32_t time, int entered) {
    int32_t fixed_x = wl_fixed(x), fixed_y = wl_fixed(y);
    if (!entered && fixed_x == drag->last_x && fixed_y == drag->last_y) return;
    drag->last_x = fixed_x;
    drag->last_y = fixed_y;
    WlMsg msg;
    msg_begin(&msg, drag->device, 3); // motion
    msg_u32(&msg, time);
    msg_i32(&msg, fixed_x);
    msg_i32(&msg, fixed_y);
    client_send(drag->client, &msg);
    client_flush(drag->client);
}

static void handle_host_file_drag(WaylandCompositor *comp, const HostEvent *ev) {
    WlFileDrag *drag = &comp->file_drag;
    HostFileDragPhase phase = (HostFileDragPhase)ev->u1;
    if (phase == HOST_FILE_DRAG_ENTER) {
        cancel_file_drag(comp);
        drag->id = ev->drag.id;
        drag->window = ev->win_id;
        drag->uris = ev->drag.uris ? strdup(ev->drag.uris) : NULL;
        if (!drag->uris) {
            cancel_file_drag(comp);
            return;
        }
    }
    if (!drag->id || drag->id != ev->drag.id || drag->window != ev->win_id) return;
    if (phase == HOST_FILE_DRAG_LEAVE || phase == HOST_FILE_DRAG_FAILED) {
        cancel_file_drag(comp);
        return;
    }
    if (phase == HOST_FILE_DRAG_READY) {
        if (!drag->staging || !drag->client) return;
        WlObject *obj = obj_find(drag->client, drag->offer);
        WlDataOffer *offer = obj && obj->kind == OBJ_DATA_OFFER ? obj->data : NULL;
        if (!offer || !offer->accepted || offer->action != DND_COPY) {
            cancel_file_drag(comp);
            return;
        }
        offer->dropped_uris = drag->uris;
        drag->uris = NULL;
        WlMsg msg;
        msg_begin(&msg, drag->device, 4); // drop
        client_send(drag->client, &msg);
        leave_file_drag_target(comp);
        *drag = (WlFileDrag){0};
        return;
    }
    if (drag->staging) return;

    WlClient *client = NULL;
    double x, y;
    WlSurface *surface = host_file_drag_target(comp, ev, &client, &x, &y);
    int same_target = surface && client == drag->client && surface->obj_id == drag->surface;
    if (phase == HOST_FILE_DRAG_DROP) {
        WlObject *obj = same_target ? obj_find(client, drag->offer) : NULL;
        WlDataOffer *offer = obj && obj->kind == OBJ_DATA_OFFER ? obj->data : NULL;
        if (!offer || !offer->accepted || offer->action != DND_COPY) {
            cancel_file_drag(comp);
            return;
        }
        drag->staging = 1;
        move_file_drag(drag, x, y, ev->time_ms, 0);
        set_file_drag_status(comp, HOST_FILE_DRAG_STAGING);
        return;
    }

    if (!same_target) {
        leave_file_drag_target(comp);
        if (!surface || !enter_file_drag_target(comp, client, surface, x, y)) {
            set_file_drag_status(comp, HOST_FILE_DRAG_REJECTED);
            return;
        }
    }
    move_file_drag(drag, x, y, ev->time_ms, !same_target);
}

static void dispatch_host_event(WaylandCompositor *comp, const HostEvent *ev) {
    if (ev->kind == EV_FILE_EXPORT) {
        handle_file_export_status(comp, ev);
        return;
    }
    if (comp->file_export.id && comp->file_export.phase == EXPORT_DRAGGING &&
        ev->kind <= EV_POINTER_LEAVE) return;

    if (ev->kind == EV_FILE_DRAG) {
        handle_host_file_drag(comp, ev);
        return;
    }
    if (ev->kind == EV_OUTPUTS_CHANGED) {
        refresh_display_outputs(comp);
        return;
    }
    if (ev->kind == EV_DEACTIVATE) {
        dismiss_other_grabs(comp, NULL, NULL);
        WlClient *owner = comp->pointer_client;
        if (owner) {
            pointer_leave(owner);
            owner->pointer_buttons = 0;
            client_flush(owner);
        }
        return;
    }
    if (ev->kind == EV_CLIPBOARD_CHANGED) {
        refresh_host_clipboard(comp);
        return;
    }
    WlClient *c = NULL;
    WlSurface *s = find_surface_by_win(comp, ev->win_id, &c);
    if (!s || !c) return;

    switch (ev->kind) {
    case EV_WINDOW_LOCATION:
        if (ev->location.revision == comp->output_revision) {
            s->location = ev->location;
            update_window_outputs(c, s);
        }
        break;

    case EV_POINTER_MOTION: {
        if (comp->pointer_client && comp->pointer_client != c) {
            WlClient *owner = comp->pointer_client;
            if (owner->pointer_buttons) break;
            pointer_leave(owner);
            client_flush(owner);
        }
        WlSurface *previous = find_surface(c, c->pointer_focus_surface);
        WlSurface *target;
        double x = ev->x, y = ev->y;
        int inside = 1;
        if (c->pointer_buttons) {
            target = previous;
            if (surface_root(target) != s) break;
            if (target->subsurface) {
                x -= target->subsurface->root_x;
                y -= target->subsurface->root_y;
            }
            inside = surface_accepts_pointer(target, x, y);
        } else {
            target = surface_at_pointer(c, s, &x, &y);
            if (!target) {
                if (surface_root(previous) == s) pointer_leave(c);
                break;
            }
        }
        int enter = previous != target;
        if (enter) {
            pointer_leave(c);
            c->pointer_enter_serial = ++comp->next_serial;
            c->cursor_surface_id = 0;
            c->cursor_kind = HOST_CURSOR_DEFAULT;
            comp->pointer_client = c;
            comp->pointer_window = ev->win_id;
            publish_pointer_cursor(c);
        }
        for (size_t i = 0; i < c->pointer_count; ++i) {
            uint32_t pid = c->pointer_ids[i];
            if (enter) {
                WlMsg en;
                msg_begin(&en, pid, 0); // enter
                msg_u32(&en, c->pointer_enter_serial);
                msg_u32(&en, target->obj_id);
                msg_i32(&en, wl_fixed(x));
                msg_i32(&en, wl_fixed(y));
                client_send(c, &en);
            }
            WlMsg mo;
            msg_begin(&mo, pid, 2); // motion
            msg_u32(&mo, ev->time_ms);
            msg_i32(&mo, wl_fixed(x));
            msg_i32(&mo, wl_fixed(y));
            client_send(c, &mo);
            send_pointer_frame(c, pid);
        }
        c->pointer_focus_surface = target->obj_id;
        c->pointer_inside = inside;
        break;
    }

    case EV_POINTER_LEAVE:
        if (surface_root(find_surface(c, c->pointer_focus_surface)) == s) {
            c->pointer_inside = 0;
            if (!c->pointer_buttons) pointer_leave(c);
        }
        break;

    case EV_POINTER_BUTTON: {
        if (ev->u1 == DISPLAY_BTN_LEFT && !ev->u2 && comp->file_export.id && comp->file_export.window == ev->win_id &&
            comp->file_export.phase < EXPORT_DRAGGING)
            finish_file_export(comp, 0, 1);
        if (ev->u2) dismiss_other_grabs(comp, c, s);
        uint32_t button = ev->u1 - DISPLAY_BTN_LEFT;
        if (surface_root(find_surface(c, c->pointer_focus_surface)) != s || button >= 32) break;
        uint32_t mask = 1u << button;
        if (ev->u2) {
            if (c->pointer_buttons & mask) break;
            c->pointer_buttons |= mask;
        } else {
            if (!(c->pointer_buttons & mask)) break;
            c->pointer_buttons &= ~mask;
        }
        uint32_t serial = ++comp->next_serial;
        if (button == 0) c->pointer_left_serial = ev->u2 ? serial : 0;
        if (c->pointer_count) remember_input_serial(c, s, serial);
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
        if (!c->pointer_buttons && !c->pointer_inside) pointer_leave(c);
        break;
    }

    case EV_POINTER_AXIS:
        if (surface_root(find_surface(c, c->pointer_focus_surface)) != s) break;
        for (size_t i = 0; i < c->pointer_count; ++i) {
            uint32_t pid = c->pointer_ids[i];
            WlMsg m;
            msg_begin(&m, pid, 4); // axis
            msg_u32(&m, ev->time_ms);
            msg_u32(&m, ev->u1);
            msg_i32(&m, wl_fixed(ev->x));
            client_send(c, &m);
            send_pointer_frame(c, pid);
        }
        break;

    case EV_POINTER_PINCH:
        if (comp->pointer_client == c && comp->pointer_window == ev->win_id && c->pointer_focus_surface)
            dispatch_pointer_pinch(c, ev);
        break;

    case EV_FOCUS:
        surface_keyboard_focus(c, s, (int)ev->u1);
        break;

    case EV_IME_EDIT: {
        WlTextInput *ti = active_text_input(c);
        if (!ti || ti->focused_surface != s->obj_id || ti->session != ev->ime.session) break;
        if (ev->ime.surrounding_revision || ev->u1 || ev->u2) {
            if (!ti->fresh_surrounding || !ti->surrounding.present || ti->sensitive ||
                ev->ime.surrounding_revision != ti->surrounding_revision) break;
            uint32_t cursor = ti->surrounding.cursor, anchor = ti->surrounding.anchor;
            uint32_t first = cursor < anchor ? cursor : anchor, last = cursor > anchor ? cursor : anchor;
            const char *text = ti->surrounding.text;
            size_t size = strlen(text);
            if (ev->u1 > first || ev->u2 > size - last ||
                !utf8_boundary(text, size, first - ev->u1) || !utf8_boundary(text, size, last + ev->u2)) break;
        }
        send_text_edit(c, ti, (HostTextEdit){
            .commit = ev->u3, .text = ev->ime.text,
            .delete_before = ev->u1, .delete_after = ev->u2,
            .cursor_begin = ev->w, .cursor_end = ev->h,
        });
        break;
    }

    case EV_KEY: {
        if (c->keyboard_focus_surface != s->obj_id) surface_keyboard_focus(c, s, 1);
        uint32_t mods_serial = ++comp->next_serial;
        uint32_t key_serial = ++comp->next_serial;
        if (c->keyboard_count) remember_input_serial(c, s, key_serial);
        for (size_t i = 0; i < c->keyboard_count; ++i) {
            uint32_t kid = c->keyboard_ids[i];
            WlMsg md;
            msg_begin(&md, kid, 4); // modifiers
            msg_u32(&md, mods_serial);
            msg_u32(&md, ev->u3); // depressed
            msg_u32(&md, ev->u4); // latched
            msg_u32(&md, (uint32_t)ev->w); // locked
            msg_u32(&md, 0);
            client_send(c, &md);

            WlMsg k;
            msg_begin(&k, kid, 3); // key
            msg_u32(&k, key_serial);
            msg_u32(&k, ev->time_ms);
            msg_u32(&k, ev->u1); // linux keycode
            msg_u32(&k, ev->u2); // 0=released, 1=pressed
            client_send(c, &k);
        }
        break;
    }

    case EV_POPUP_WORK_AREA:
        for (size_t i = 0; i < c->object_count; ++i) {
            WlObject *o = &c->objects[i];
            WlSurface *popup = o->kind == OBJ_SURFACE ? o->data : NULL;
            if (popup && popup->xdg_configured && popup->popup && popup->popup->positioner.reactive &&
                popup->parent_surface_id == s->obj_id)
                configure_popup(c, popup, NULL);
        }
        break;

    case EV_CONFIGURE:
        if (s->xdg_toplevel_id && ev->w > 0 && ev->h > 0) {
            int32_t width = ev->w;
            int32_t height = ev->h;
            s->maximized = (int)ev->u1;
            if (!s->maximized && !s->fullscreen) {
                HostWindowSizeLimits limits = s->size_limits;
                width = constrain_dimension(width, limits.min_width, limits.max_width);
                height = constrain_dimension(height, limits.min_height, limits.max_height);
            }
            if (ev->u2) {
                WlLiveResize *resize = &s->resize;
                if (!resize->active || width != s->width || height != s->height) {
                    if (!resize->pending_target) resize->pending_since_ms = ev->time_ms;
                    resize->pending_target = 1;
                    resize->target_ms = ev->time_ms;
                    resize->queued_us = ev->queued_us;
                }
                resize->active = 1;
            }
            s->width = width;
            s->height = height;
            if (!ev->u2) {
                uint32_t serial = send_host_resize(c, s, 0, ev->queued_us);
                s->resize = (WlLiveResize){0};
                client_flush(c);
                if (c->comp->resize_trace.emit)
                    trace_resize_event(c->comp, HOST_RESIZE_FLUSH, now_us(), ev->queued_us,
                                       s->win_id, serial, (uint32_t)c->out_len);
                return;
            }
        }
        break;

    case EV_FULLSCREEN:
        if (s->xdg_toplevel_id) {
            if (s->fullscreen != (int)ev->u1) dismiss_child_popups(c, s->obj_id);
            s->fullscreen = (int)ev->u1;
            s->maximized = (int)ev->u2;
            s->width = ev->w;
            s->height = ev->h;
            s->resize = (WlLiveResize){0};
            s->resize_trace_since_us = 0;
            s->resize_final_us = 0;
            configure_window_controls(c, s);
            send_host_resize(c, s, 0, 0);
        }
        break;

    case EV_CLOSE:
        if (s->xdg_toplevel_id) {
            dismiss_child_popups(c, s->obj_id);
            WlMsg cl;
            msg_begin(&cl, s->xdg_toplevel_id, 1); // xdg_toplevel.close
            client_send(c, &cl);
        }
        break;

    case EV_FILE_DRAG:
    case EV_FILE_EXPORT:
    case EV_CLIPBOARD_CHANGED:
    case EV_DEACTIVATE:
    case EV_OUTPUTS_CHANGED:
        break;
    }
    client_flush(c);
}

// ============================================================================
// Thread-Safe Callback Pushers (invoked by Cocoa / Win32 UI thread)
// ============================================================================

static int push_event(WaylandCompositor *comp, const HostEvent *ev) {
    int need_wake = 1;
    pthread_mutex_lock(&comp->ev_lock);
    if (comp->ev_count > 0) {
        size_t last = (comp->ev_head + comp->ev_count - 1) % WL_EVENT_QUEUE;
        if (comp->ev_queue[last].kind == ev->kind && comp->ev_queue[last].win_id == ev->win_id) {
            int merge_resize = ev->kind == EV_CONFIGURE && (comp->ev_queue[last].u2 || !ev->u2);
            int merge_drag = ev->kind == EV_FILE_DRAG && ev->u1 == HOST_FILE_DRAG_MOTION &&
                comp->ev_queue[last].u1 == HOST_FILE_DRAG_MOTION && comp->ev_queue[last].drag.id == ev->drag.id;
            int merge_pinch = ev->kind == EV_POINTER_PINCH && ev->u1 == HOST_PINCH_UPDATE &&
                comp->ev_queue[last].u1 == HOST_PINCH_UPDATE;
            if (ev->kind == EV_POINTER_MOTION || merge_resize || merge_drag || merge_pinch || ev->kind == EV_CLIPBOARD_CHANGED ||
                ev->kind == EV_WINDOW_LOCATION || ev->kind == EV_OUTPUTS_CHANGED) {
                comp->ev_queue[last] = *ev;
                need_wake = 0;
            } else if (ev->kind == EV_POINTER_AXIS && comp->ev_queue[last].u1 == ev->u1) {
                comp->ev_queue[last].x += ev->x;
                comp->ev_queue[last].time_ms = ev->time_ms;
                need_wake = 0;
            }
        }
    }
    int queued = !need_wake || comp->ev_count < WL_EVENT_QUEUE;
    if (need_wake && queued) {
        size_t tail = (comp->ev_head + comp->ev_count) % WL_EVENT_QUEUE;
        comp->ev_queue[tail] = *ev;
        comp->ev_count++;
    }
    int trace = queued && ev->kind == EV_CONFIGURE && !ev->u2 && comp->resize_trace.emit;
    uint64_t enqueued_at = trace ? now_us() : 0;
    uint32_t depth = (uint32_t)comp->ev_count;
    pthread_mutex_unlock(&comp->ev_lock);
    if (need_wake && queued) {
        char b = 1;
        (void)write(comp->wake_pipe[1], &b, 1);
    }
    if (trace)
        trace_resize_event(comp, HOST_RESIZE_ENQUEUE, enqueued_at, ev->queued_us, ev->win_id, 0, depth);
    return queued;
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

static void cb_pointer_pinch(void *ctx, uint32_t win_id, HostPinchPhase phase, double scale, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_POINTER_PINCH, .win_id = win_id, .u1 = phase, .x = scale, .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_pointer_leave(void *ctx, uint32_t win_id) {
    HostEvent ev = {.kind = EV_POINTER_LEAVE, .win_id = win_id};
    push_event(ctx, &ev);
}

static void cb_key(void *ctx, uint32_t win_id, uint32_t keycode, uint32_t pressed,
                   uint32_t dep, uint32_t lat, uint32_t lck, uint32_t time_ms) {
    HostEvent ev = {.kind = EV_KEY, .win_id = win_id, .u1 = keycode, .u2 = pressed,
                    .u3 = dep, .u4 = lat, .w = (int32_t)lck, .time_ms = time_ms};
    push_event(ctx, &ev);
}

static void cb_ime_edit(void *ctx, uint32_t win_id, HostTextEdit edit) {
    if (!edit.session) return;
    HostEvent ev = {.kind = EV_IME_EDIT, .win_id = win_id,
                    .w = edit.cursor_begin, .h = edit.cursor_end,
                    .u1 = edit.delete_before, .u2 = edit.delete_after, .u3 = (uint32_t)edit.commit,
                    .ime = {.session = edit.session, .surrounding_revision = edit.surrounding_revision}};
    if (edit.text) {
        if (strlen(edit.text) > HOST_TEXT_INPUT_MAX_BYTES) return;
        ev.ime.text = strdup(edit.text);
        if (!ev.ime.text) return;
    }
    if (!push_event(ctx, &ev)) free(ev.ime.text);
}

static void cb_file_drag(void *ctx, uint32_t win_id, HostFileDragEvent drag) {
    WaylandCompositor *comp = ctx;
    HostEvent event = {.kind = EV_FILE_DRAG, .win_id = win_id, .x = drag.x, .y = drag.y,
                       .u1 = drag.phase, .time_ms = drag.time_ms, .drag.id = drag.id};
    if (drag.phase == HOST_FILE_DRAG_ENTER && drag.uri_list &&
        strnlen(drag.uri_list, HOST_FILE_URI_LIST_MAX_BYTES + 1) <= HOST_FILE_URI_LIST_MAX_BYTES)
        event.drag.uris = strdup(drag.uri_list);
    if (!push_event(comp, &event)) {
        free(event.drag.uris);
        if (comp->hal.win_set_file_drag_status)
            comp->hal.win_set_file_drag_status(comp->hal.ctx, win_id, drag.id, HOST_FILE_DRAG_REJECTED);
    }
}

static void cb_file_export(void *ctx, uint32_t win_id, uint64_t id, HostFileExportStatus status) {
    HostEvent event = {.kind = EV_FILE_EXPORT, .win_id = win_id, .u1 = status, .drag.id = id};
    push_event(ctx, &event);
}

static void cb_focus(void *ctx, uint32_t win_id, int focused) {
    HostEvent ev = {.kind = EV_FOCUS, .win_id = win_id, .u1 = (uint32_t)(focused ? 1 : 0)};
    push_event(ctx, &ev);
}

static void cb_deactivate(void *ctx) {
    HostEvent ev = {.kind = EV_DEACTIVATE};
    push_event(ctx, &ev);
}

static void cb_popup_work_area_changed(void *ctx, uint32_t win_id) {
    HostEvent ev = {.kind = EV_POPUP_WORK_AREA, .win_id = win_id};
    push_event(ctx, &ev);
}

static void cb_outputs_changed(void *ctx) {
    HostEvent ev = {.kind = EV_OUTPUTS_CHANGED};
    push_event(ctx, &ev);
}

static void cb_window_location(void *ctx, uint32_t win_id, HostWindowLocation location) {
    HostEvent ev = {.kind = EV_WINDOW_LOCATION, .win_id = win_id, .location = location};
    push_event(ctx, &ev);
}

static void cb_configure(void *ctx, uint32_t win_id, int32_t w, int32_t h, int maximized, int resizing) {
    WaylandCompositor *comp = ctx;
    uint64_t stamp = now_us();
    HostEvent ev = {.kind = EV_CONFIGURE, .win_id = win_id, .w = w, .h = h,
                    .u1 = (uint32_t)(maximized ? 1 : 0), .u2 = (uint32_t)(resizing ? 1 : 0),
                    .time_ms = (uint32_t)(stamp / 1000u), .queued_us = stamp};
    push_event(comp, &ev);
}

static void cb_fullscreen(void *ctx, uint32_t win_id, int32_t width, int32_t height, int fullscreen, int maximized) {
    HostEvent ev = {.kind = EV_FULLSCREEN, .win_id = win_id, .w = width, .h = height,
                    .u1 = fullscreen != 0, .u2 = maximized != 0};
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

// ============================================================================
// Public Compositor API
// ============================================================================

WaylandCompositor *wayland_compositor_create(const char *socket_path, const HostDisplayHal *hal) {
    if (!socket_path || !*socket_path || !hal) return NULL;
    WaylandCompositor *comp = calloc(1, sizeof(*comp));
    if (!comp) return NULL;
    comp->listen_fd = -1;
    comp->wake_pipe[0] = comp->wake_pipe[1] = -1;
    comp->keymap_fd = -1;
    comp->hal = *hal;
    comp->next_output_global = FIRST_OUTPUT_GLOBAL;
    refresh_display_outputs(comp);
    refresh_host_clipboard(comp);
    const char *trace = getenv("VMIA_RESIZE_TRACE");
    comp->trace_resize = trace && strcmp(trace, "1") == 0;
    if (hal->get_window_controls_area)
        comp->window_controls_area = hal->get_window_controls_area(hal->ctx);
    snprintf(comp->socket_path, sizeof(comp->socket_path), "%s", socket_path);
    pthread_mutex_init(&comp->ev_lock, NULL);
    pthread_cond_init(&comp->gpu_event_done, NULL);

    if (pipe(comp->wake_pipe) != 0) goto fail;
    fcntl(comp->wake_pipe[0], F_SETFD, FD_CLOEXEC);
    fcntl(comp->wake_pipe[1], F_SETFD, FD_CLOEXEC);
    fcntl(comp->wake_pipe[0], F_SETFL, O_NONBLOCK);
    fcntl(comp->wake_pipe[1], F_SETFL, O_NONBLOCK);

    comp->keymap_fd = create_keymap_fd(&comp->keymap_size);

    comp->listen_fd = socket(AF_UNIX, SOCK_STREAM, 0);
    if (comp->listen_fd < 0) goto fail;
    fcntl(comp->listen_fd, F_SETFD, FD_CLOEXEC);
    fcntl(comp->listen_fd, F_SETFL, O_NONBLOCK);

    struct sockaddr_un addr = {.sun_family = AF_UNIX};
    size_t slen = strlen(socket_path);
    if (slen >= sizeof(addr.sun_path)) goto fail;
    memcpy(addr.sun_path, socket_path, slen + 1);
    unlink(socket_path);
    if (bind(comp->listen_fd, (struct sockaddr *)&addr, sizeof(addr)) != 0) goto fail;
    chmod(socket_path, 0700);
    if (listen(comp->listen_fd, 16) != 0) goto fail;
    return comp;

fail:
    wayland_compositor_destroy(comp);
    return NULL;
}

void wayland_compositor_set_resize_trace(WaylandCompositor *comp, HostResizeTrace trace) {
    comp->resize_trace = trace;
}

void wayland_compositor_enable_gpu_lifecycle(WaylandCompositor *comp) {
    comp->gpu_lifecycle_enabled = 1;
}

static int issue_gpu_event(WaylandCompositor *comp, GpuLifecycleEvent event, uint64_t generation) {
    if (!comp || !comp->gpu_lifecycle_enabled) return 0;
    struct timespec deadline;
    if (clock_gettime(CLOCK_REALTIME, &deadline)) return errno;
    deadline.tv_sec += 5;
    pthread_mutex_lock(&comp->ev_lock);
    comp->gpu_event = event;
    comp->gpu_generation = generation;
    if (event == GPU_EVENT_PREPARE && !++comp->gpu_ticket) ++comp->gpu_ticket;
    comp->gpu_result = EINPROGRESS;
    ssize_t wake;
    do { wake = write(comp->wake_pipe[1], "g", 1); } while (wake < 0 && errno == EINTR);
    while (comp->gpu_result == EINPROGRESS) {
        int error = pthread_cond_timedwait(&comp->gpu_event_done, &comp->ev_lock, &deadline);
        if (error && comp->gpu_result == EINPROGRESS) comp->gpu_result = error;
    }
    int result = comp->gpu_result;
    comp->gpu_event = GPU_EVENT_NONE;
    pthread_mutex_unlock(&comp->ev_lock);
    return result;
}

int wayland_compositor_prepare_gpu(WaylandCompositor *comp) {
    return issue_gpu_event(comp, GPU_EVENT_PREPARE, 0);
}

int wayland_compositor_resume_gpu(WaylandCompositor *comp, uint64_t generation) {
    return issue_gpu_event(comp, GPU_EVENT_RESUME, generation);
}

void wayland_compositor_callbacks(WaylandCompositor *comp, HostDisplayCallbacks *out) {
    *out = (HostDisplayCallbacks){
        .ctx = comp,
        .on_pointer_motion = cb_pointer_motion,
        .on_pointer_button = cb_pointer_button,
        .on_pointer_axis   = cb_pointer_axis,
        .on_pointer_pinch  = cb_pointer_pinch,
        .on_pointer_leave  = cb_pointer_leave,
        .on_key            = cb_key,
        .on_ime_edit           = cb_ime_edit,
        .on_file_drag           = cb_file_drag,
        .on_file_export         = cb_file_export,
        .on_focus             = cb_focus,
        .on_deactivate        = cb_deactivate,
        .on_popup_work_area_changed = cb_popup_work_area_changed,
        .on_outputs_changed   = cb_outputs_changed,
        .on_window_location   = cb_window_location,
        .on_configure         = cb_configure,
        .on_fullscreen        = cb_fullscreen,
        .on_close             = cb_close,
        .on_clipboard_changed = cb_clipboard_changed,
    };
}

void wayland_compositor_stop(WaylandCompositor *comp) {
    if (!comp) return;
    comp->stop = 1;
    if (comp->wake_pipe[1] >= 0) {
        char b = 1;
        (void)write(comp->wake_pipe[1], &b, 1);
    }
}

static void accept_client(WaylandCompositor *comp) {
    for (;;) {
        int fd = accept(comp->listen_fd, NULL, NULL);
        if (fd < 0) break;
        fcntl(fd, F_SETFD, FD_CLOEXEC);
        fcntl(fd, F_SETFL, O_NONBLOCK);
#ifdef SO_NOSIGPIPE
        int one = 1;
        setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
        size_t slot = WL_MAX_CLIENTS;
        for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
            if (!comp->clients[i]) { slot = i; break; }
        }
        if (slot == WL_MAX_CLIENTS) { close(fd); continue; }
        WlClient *c = calloc(1, sizeof(*c));
        if (!c) { close(fd); continue; }
        c->comp = comp;
        c->fd = fd;
        obj_add(c, 1, OBJ_DISPLAY, 1, NULL);
        comp->clients[slot] = c;
    }
}

static int flush_due_surface_events(WaylandCompositor *comp) {
    uint32_t t = now_ms();
    int min_wait = 50;
    for (size_t ci = 0; ci < WL_MAX_CLIENTS; ++ci) {
        WlClient *c = comp->clients[ci];
        if (!c || c->dead) continue;
        int sent = 0;
        for (size_t oi = 0; oi < c->object_count; ++oi) {
            if (c->objects[oi].kind != OBJ_SURFACE || !c->objects[oi].data) continue;
            WlSurface *s = c->objects[oi].data;
            int resize_wait = flush_live_resize(c, s, t);
            if (resize_wait == 0) sent = 1;
            else if (resize_wait > 0 && resize_wait < min_wait) min_wait = resize_wait;
            WlSubsurface *sub = s->subsurface;
            if (s->is_subsurface) {
                if (!sub || !sub->visible || !sub->callbacks || sub->callbacks->state != SUB_CURRENT) continue;
            } else if (!s->pending_frame_cb || (!s->is_xdg && !s->is_cursor)) continue;
            if (s->is_cursor && (!s->cursor_frame_committed || c != comp->pointer_client ||
                s->obj_id != c->cursor_surface_id || !s->cursor_image.pixels)) continue;
            uint32_t elapsed = t - s->last_frame_ms;
            if (s->last_frame_ms == 0 || elapsed >= 8u) {
                if (sub) {
                    while (sub->callbacks && sub->callbacks->state == SUB_CURRENT) {
                        WlSubsurfaceCallback *cb = sub->callbacks;
                        sub->callbacks = cb->next;
                        send_callback_done(c, cb->id, t);
                        free(cb);
                    }
                    if (!sub->callbacks) sub->callback_end = &sub->callbacks;
                } else {
                    uint32_t cb = s->pending_frame_cb;
                    s->pending_frame_cb = 0;
                    s->cursor_frame_committed = 0;
                    send_callback_done(c, cb, t);
                }
                s->last_frame_ms = t;
                sent = 1;
            } else {
                int rem = (int)(8u - elapsed);
                if (rem < 1) rem = 1;
                if (rem < min_wait) min_wait = rem;
            }
        }
        if (sent) client_flush(c);
    }
    return min_wait;
}

static void finish_clipboard_read(WaylandCompositor *comp, size_t format, int complete) {
    WlClipboardImport *import = &comp->clipboard_import;
    WlClipboardRead *read_slot = &import->reads[format];
    HostClipboardData *data = &import->clipboard->data[format];
    close(read_slot->fd);
    read_slot->active = 0;
    if (!complete) {
        import->length -= data->length;
        free(data->bytes);
        *data = (HostClipboardData){0};
    } else if (!data->bytes) {
        data->bytes = malloc(1); // Represent a valid empty transfer separately from a missing format.
    }
    if (--import->pending) return;

    WlClipboard *clipboard = import->clipboard;
    import->clipboard = NULL;
    reset_clipboard_import(import);
    if (clipboard_has_data(clipboard)) export_clipboard(comp, clipboard);
    else clipboard_release(clipboard);
}

static void handle_clipboard_read(WaylandCompositor *comp, size_t format) {
    WlClipboardImport *import = &comp->clipboard_import;
    WlClipboardRead *read_slot = &import->reads[format];
    HostClipboardData *data = &import->clipboard->data[format];
    uint8_t bytes[65536];
    ssize_t n = read(read_slot->fd, bytes, sizeof(bytes));
    if (n > 0) {
        if ((size_t)n > HOST_CLIPBOARD_MAX_BYTES - data->length || (size_t)n > HOST_CLIPBOARD_TOTAL_BYTES - import->length) {
            finish_clipboard_read(comp, format, 0);
            return;
        }
        size_t end = data->length + (size_t)n;
        if (end > read_slot->capacity) {
            size_t capacity = read_slot->capacity * 2;
            if (capacity < end) capacity = end;
            if (capacity > HOST_CLIPBOARD_MAX_BYTES) capacity = HOST_CLIPBOARD_MAX_BYTES;
            void *copy = realloc(data->bytes, capacity);
            if (!copy) {
                finish_clipboard_read(comp, format, 0);
                return;
            }
            data->bytes = copy;
            read_slot->capacity = capacity;
        }
        memcpy((uint8_t *)data->bytes + data->length, bytes, (size_t)n);
        data->length = end;
        import->length += (size_t)n;
        import->last_read = now_ms();
    } else if (!n) {
        finish_clipboard_read(comp, format, 1);
    } else if (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR) {
        finish_clipboard_read(comp, format, 0);
    }
}

static ssize_t write_clipboard_bytes(int fd, const void *bytes, size_t length) {
#ifdef F_SETNOSIGPIPE
    return write(fd, bytes, length);
#else
    // A receiver can close its pipe midway through a transfer.
    sigset_t blocked, previous, pending;
    sigemptyset(&blocked);
    sigaddset(&blocked, SIGPIPE);
    int error = pthread_sigmask(SIG_BLOCK, &blocked, &previous);
    if (error) { errno = error; return -1; }
    sigpending(&pending);
    int had_sigpipe = sigismember(&pending, SIGPIPE);
    ssize_t result = write(fd, bytes, length);
    error = errno;
    if (result < 0 && error == EPIPE && !had_sigpipe) {
        sigpending(&pending);
        if (sigismember(&pending, SIGPIPE)) {
            int signum;
            sigwait(&blocked, &signum);
        }
    }
    pthread_sigmask(SIG_SETMASK, &previous, NULL);
    errno = error;
    return result;
#endif
}

static void handle_data_write(WlDataWrite *transfer) {
    size_t length = transfer->length - transfer->offset;
    if (length > 65536) length = 65536;
    ssize_t n = write_clipboard_bytes(transfer->fd, (const uint8_t *)transfer->data + transfer->offset, length);
    if (n > 0) {
        transfer->offset += (size_t)n;
        transfer->last_write = now_ms();
        if (transfer->offset == transfer->length) reset_data_write(transfer);
    } else if (n == 0 || (errno != EAGAIN && errno != EWOULDBLOCK && errno != EINTR)) {
        reset_data_write(transfer);
    }
}

static int clipboard_poll_timeout(WaylandCompositor *comp, int timeout) {
    uint32_t now = now_ms();
    WlClipboardImport *import = &comp->clipboard_import;
    if (import->clipboard) {
        uint32_t elapsed = now - import->last_read;
        if (elapsed >= WL_CLIPBOARD_TIMEOUT_MS) {
            for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i)
                if (import->reads[i].active) finish_clipboard_read(comp, i, 0);
        } else {
            int remaining = WL_CLIPBOARD_TIMEOUT_MS - (int)elapsed;
            if (timeout < 0 || remaining < timeout) timeout = remaining;
        }
    }
    for (size_t i = 0; i < WL_DATA_WRITES; ++i) {
        WlDataWrite *transfer = &comp->data_writes[i];
        if (!transfer->data) continue;
        uint32_t elapsed = now - transfer->last_write;
        if (elapsed >= WL_CLIPBOARD_TIMEOUT_MS) reset_data_write(transfer);
        else {
            int remaining = WL_CLIPBOARD_TIMEOUT_MS - (int)elapsed;
            if (timeout < 0 || remaining < timeout) timeout = remaining;
        }
    }
    return timeout;
}

void wayland_compositor_run(WaylandCompositor *comp) {
    if (!comp) return;
    while (!comp->stop) {
        int timeout_ms = clipboard_poll_timeout(comp, flush_due_surface_events(comp));
        enum { FILE_EXPORT_START_TIMEOUT_MS = 2000 };
        if (comp->file_export.id && comp->file_export.phase < EXPORT_DRAGGING) {
            uint32_t elapsed = now_ms() - comp->file_export.started;
            if (elapsed >= FILE_EXPORT_START_TIMEOUT_MS) finish_file_export(comp, 0, 1);
            else {
                int remaining = FILE_EXPORT_START_TIMEOUT_MS - (int)elapsed;
                if (timeout_ms < 0 || remaining < timeout_ms) timeout_ms = remaining;
            }
        }
        struct pollfd pfds[3 + HOST_CLIPBOARD_FORMAT_COUNT + WL_DATA_WRITES + WL_MAX_CLIENTS];
        int read_indices[HOST_CLIPBOARD_FORMAT_COUNT], write_indices[WL_DATA_WRITES];
        int map[WL_MAX_CLIENTS];
        nfds_t nfds = 0;
        pfds[nfds++] = (struct pollfd){.fd = comp->listen_fd, .events = POLLIN};
        pfds[nfds++] = (struct pollfd){.fd = comp->wake_pipe[0], .events = POLLIN};
        for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i) {
            read_indices[i] = -1;
            const WlClipboardRead *slot = &comp->clipboard_import.reads[i];
            if (slot->active) {
                read_indices[i] = (int)nfds;
                pfds[nfds++] = (struct pollfd){.fd = slot->fd, .events = POLLIN};
            }
        }
        for (size_t i = 0; i < WL_DATA_WRITES; ++i) {
            write_indices[i] = -1;
            const WlDataWrite *slot = &comp->data_writes[i];
            if (slot->data) {
                write_indices[i] = (int)nfds;
                pfds[nfds++] = (struct pollfd){.fd = slot->fd, .events = POLLOUT};
            }
        }
        int export_index = -1;
        if (comp->file_export.id && comp->file_export.phase == EXPORT_READING) {
            export_index = (int)nfds;
            pfds[nfds++] = (struct pollfd){.fd = comp->file_export.read_fd, .events = POLLIN};
        }
        nfds_t client_start = nfds;
        for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
            WlClient *c = comp->clients[i];
            if (!c) continue;
            short ev = POLLIN | (c->out_len > 0 ? POLLOUT : 0);
            map[nfds - client_start] = (int)i;
            pfds[nfds++] = (struct pollfd){.fd = c->fd, .events = ev};
        }

        int rc = poll(pfds, nfds, timeout_ms);
        if (rc < 0 && errno != EINTR) break;

        if (pfds[0].revents & POLLIN) accept_client(comp);

        if (pfds[1].revents & POLLIN) {
            char drain[64];
            while (read(comp->wake_pipe[0], drain, sizeof(drain)) > 0) {}
            if (comp->gpu_lifecycle_enabled) dispatch_gpu_event(comp);
            for (;;) {
                HostEvent ev;
                int has = 0;
                pthread_mutex_lock(&comp->ev_lock);
                if (comp->ev_count > 0) {
                    ev = comp->ev_queue[comp->ev_head];
                    comp->ev_head = (comp->ev_head + 1) % WL_EVENT_QUEUE;
                    comp->ev_count--;
                    has = 1;
                }
                pthread_mutex_unlock(&comp->ev_lock);
                if (!has) break;
                if (ev.kind == EV_CONFIGURE && !ev.u2 && comp->resize_trace.emit)
                    trace_resize_event(comp, HOST_RESIZE_DEQUEUE, now_us(), ev.queued_us, ev.win_id, 0, 0);
                dispatch_host_event(comp, &ev);
                if (ev.kind == EV_IME_EDIT) free(ev.ime.text);
                if (ev.kind == EV_FILE_DRAG) free(ev.drag.uris);
            }
            drain_frame_reads(comp);
        }

        for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i) {
            int index = read_indices[i];
            WlClipboardRead *slot = &comp->clipboard_import.reads[i];
            if (index >= 0 && pfds[index].revents && slot->active && slot->fd == pfds[index].fd)
                handle_clipboard_read(comp, i);
        }
        for (size_t i = 0; i < WL_DATA_WRITES; ++i) {
            int index = write_indices[i];
            WlDataWrite *slot = &comp->data_writes[i];
            if (index >= 0 && pfds[index].revents && slot->data && slot->fd == pfds[index].fd)
                handle_data_write(slot);
        }

        if (export_index >= 0 && pfds[export_index].revents && comp->file_export.id &&
            comp->file_export.phase == EXPORT_READING && comp->file_export.read_fd == pfds[export_index].fd)
            read_file_export_uris(comp);

        for (nfds_t k = client_start; k < nfds; ++k) {
            int ci = map[k - client_start];
            WlClient *c = comp->clients[ci];
            if (!c) continue;
            if (pfds[k].revents & (POLLERR | POLLNVAL)) c->dead = 1;
            if (!c->dead && (pfds[k].revents & POLLOUT)) client_flush(c);
            if (!c->dead && (pfds[k].revents & (POLLIN | POLLHUP))) client_read(c);
            if (c->dead) {
                client_destroy(c);
                comp->clients[ci] = NULL;
            }
        }
    }
}

void wayland_compositor_destroy(WaylandCompositor *comp) {
    if (!comp) return;
    cancel_file_drag(comp);
    finish_file_export(comp, 0, 1);
    reset_clipboard_import(&comp->clipboard_import);
    for (size_t i = 0; i < WL_DATA_WRITES; ++i) reset_data_write(&comp->data_writes[i]);
    clipboard_release(comp->clipboard);
    comp->clipboard = NULL;
    for (size_t i = 0; i < WL_MAX_CLIENTS; ++i) {
        if (comp->clients[i]) {
            client_destroy(comp->clients[i]);
            comp->clients[i] = NULL;
        }
    }
    if (comp->hal.drain_frames) comp->hal.drain_frames(comp->hal.ctx);
    drain_frame_reads(comp);
    if (comp->listen_fd >= 0) close(comp->listen_fd);
    if (comp->socket_path[0]) unlink(comp->socket_path);
    if (comp->wake_pipe[0] >= 0) close(comp->wake_pipe[0]);
    if (comp->wake_pipe[1] >= 0) close(comp->wake_pipe[1]);
    if (comp->keymap_fd >= 0) close(comp->keymap_fd);
    for (size_t i = 0; i < comp->ev_count; ++i) {
        HostEvent *ev = &comp->ev_queue[(comp->ev_head + i) % WL_EVENT_QUEUE];
        if (ev->kind == EV_IME_EDIT) free(ev->ime.text);
        if (ev->kind == EV_FILE_DRAG) free(ev->drag.uris);
    }
    pthread_cond_destroy(&comp->gpu_event_done);
    pthread_mutex_destroy(&comp->ev_lock);
    free(comp->outputs);
    free(comp);
}
