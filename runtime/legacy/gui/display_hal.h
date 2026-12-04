#ifndef ELF_RUNTIME_DISPLAY_HAL_H
#define ELF_RUNTIME_DISPLAY_HAL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

// Linux evdev button codes used in Wayland wl_pointer.button
enum {
    DISPLAY_BTN_LEFT   = 0x110,
    DISPLAY_BTN_RIGHT  = 0x111,
    DISPLAY_BTN_MIDDLE = 0x112,
};

// Wayland wl_pointer.axis
enum {
    DISPLAY_AXIS_VERTICAL   = 0,
    DISPLAY_AXIS_HORIZONTAL = 1,
};

typedef enum {
    HOST_PINCH_BEGIN,
    HOST_PINCH_UPDATE,
    HOST_PINCH_END,
    HOST_PINCH_CANCEL,
} HostPinchPhase;

// XKB modifier mask bits (standard US-QWERTY keymap)
enum {
    DISPLAY_MOD_SHIFT = 1u << 0,
    DISPLAY_MOD_LOCK  = 1u << 1,
    DISPLAY_MOD_CTRL  = 1u << 2,
    DISPLAY_MOD_ALT   = 1u << 3,
    DISPLAY_MOD_META  = 1u << 6,
};

// XDG toplevel resize edge bitmask (matches xdg_toplevel_resize_edge)
enum {
    DISPLAY_EDGE_NONE         = 0,
    DISPLAY_EDGE_TOP          = 1,
    DISPLAY_EDGE_BOTTOM       = 2,
    DISPLAY_EDGE_LEFT         = 4,
    DISPLAY_EDGE_TOP_LEFT     = 5,
    DISPLAY_EDGE_BOTTOM_LEFT  = 6,
    DISPLAY_EDGE_RIGHT        = 8,
    DISPLAY_EDGE_TOP_RIGHT    = 9,
    DISPLAY_EDGE_BOTTOM_RIGHT = 10,
};

typedef struct {
    int32_t x, y, width, height;
} HostSurfaceRect;

typedef struct {
    uint32_t id;
    HostSurfaceRect bounds; // Logical desktop coordinates, relative to the primary display's top-left.
    int32_t scale, width_mm, height_mm, refresh_mhz;
    char description[128];
} HostDisplayOutput;

typedef struct {
    uint64_t revision;
    uint32_t display_id;
    HostSurfaceRect bounds;  // Visible Cocoa content bounds, empty while hidden.
    HostSurfaceRect surface; // Placement of the root buffer, in the same desktop coordinates.
} HostWindowLocation;

enum { HOST_TEXT_INPUT_MAX_BYTES = 4000 };

typedef struct {
    uint64_t session, surrounding_revision;
    const char *surrounding; // Borrowed UTF-8 snapshot, NULL when unavailable.
    uint32_t cursor, anchor; // UTF-8 byte offsets in surrounding.
    HostSurfaceRect caret;   // Surface coordinates, zero height when unavailable.
} HostTextInputState;

typedef struct {
    uint64_t session, surrounding_revision;
    const char *text;                 // Borrowed UTF-8. NULL clears preedit.
    int32_t cursor_begin, cursor_end;  // UTF-8 byte offsets within preedit.
    uint32_t delete_before, delete_after; // UTF-8 bytes outside the guest selection.
    int commit;
} HostTextEdit;

typedef enum {
    HOST_FILE_DRAG_ENTER,
    HOST_FILE_DRAG_MOTION,
    HOST_FILE_DRAG_LEAVE,
    HOST_FILE_DRAG_DROP,
    HOST_FILE_DRAG_READY,
    HOST_FILE_DRAG_FAILED,
} HostFileDragPhase;

typedef enum {
    HOST_FILE_DRAG_PENDING,
    HOST_FILE_DRAG_REJECTED,
    HOST_FILE_DRAG_COPY,
    HOST_FILE_DRAG_STAGING,
} HostFileDragStatus;

enum { HOST_FILE_URI_LIST_MAX_BYTES = 256 * 1024 };

typedef struct {
    uint64_t id;
    HostFileDragPhase phase;
    double x, y;
    uint32_t time_ms;
    const char *uri_list; // Borrowed text/uri-list on enter, with paths in the guest filesystem.
} HostFileDragEvent;

typedef enum {
    HOST_FILE_EXPORT_STARTED,
    HOST_FILE_EXPORT_DROPPED,
    HOST_FILE_EXPORT_FINISHED,
    HOST_FILE_EXPORT_CANCELLED,
} HostFileExportStatus;

typedef struct {
    void *ctx;
    void (*on_pointer_motion)(void *ctx, uint32_t win_id, double x, double y, uint32_t time_ms);
    void (*on_pointer_button)(void *ctx, uint32_t win_id, uint32_t linux_button, uint32_t pressed, uint32_t time_ms);
    void (*on_pointer_axis)(void *ctx, uint32_t win_id, uint32_t axis, double value, uint32_t time_ms);
    // Scale is relative to the start of the two-finger gesture.
    void (*on_pointer_pinch)(void *ctx, uint32_t win_id, HostPinchPhase phase, double scale, uint32_t time_ms);
    void (*on_pointer_leave)(void *ctx, uint32_t win_id);
    void (*on_key)(void *ctx, uint32_t win_id, uint32_t linux_keycode, uint32_t pressed,
                   uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t time_ms);
    void (*on_ime_edit)(void *ctx, uint32_t win_id, HostTextEdit edit);
    void (*on_file_drag)(void *ctx, uint32_t win_id, HostFileDragEvent event);
    void (*on_file_export)(void *ctx, uint32_t win_id, uint64_t id, HostFileExportStatus status);
    void (*on_outputs_changed)(void *ctx);
    void (*on_window_location)(void *ctx, uint32_t win_id, HostWindowLocation location);
    void (*on_focus)(void *ctx, uint32_t win_id, int focused);
    void (*on_deactivate)(void *ctx);
    void (*on_popup_work_area_changed)(void *ctx, uint32_t win_id);
    void (*on_configure)(void *ctx, uint32_t win_id, int32_t width, int32_t height, int maximized, int resizing);
    void (*on_fullscreen)(void *ctx, uint32_t win_id, int32_t width, int32_t height, int fullscreen, int maximized);
    void (*on_close)(void *ctx, uint32_t win_id);
    void (*on_clipboard_changed)(void *ctx);
} HostDisplayCallbacks;

typedef struct {
    uint32_t id;
    HostSurfaceRect rect; // Relative to the root surface, in logical units.
    void *frame;
    int32_t scale;
    int has_alpha;
} HostSurfaceLayer;

typedef struct {
    const HostSurfaceLayer *layers; // Bottom to top, with the root inserted at root_index.
    size_t count, root_index;
} HostSurfaceTree;

// Toplevel window geometry in logical units. Each zero dimension is unspecified.
typedef struct {
    int32_t min_width, min_height, max_width, max_height;
} HostWindowSizeLimits;

typedef struct {
    uint32_t parent_id;
    int modal;
} HostWindowRelation;

typedef struct {
    uint64_t commit_us; // Zero when resize tracing is inactive.
    uint32_t configure_serial;
    // Host request time for the final resize configure covered by this buffer.
    uint64_t resize_finished_us;
} HostFrameTiming;

typedef enum {
    HOST_RESIZE_CONFIGURE, HOST_RESIZE_ACK, HOST_RESIZE_COMMIT,
    HOST_RESIZE_COPY, HOST_RESIZE_SUBMIT, HOST_RESIZE_ENQUEUE, HOST_RESIZE_DEQUEUE,
    HOST_RESIZE_FLUSH, HOST_RESIZE_WAYLAND_REQUEST, HOST_RESIZE_FRAME_DROP
} HostResizeStage;

typedef struct {
    uint64_t stamp_us, started_us;
    uint32_t window, serial, detail;
    HostResizeStage stage;
} HostResizeEvent;

typedef struct {
    void *ctx;
    void (*emit)(void *ctx, HostResizeEvent event);
} HostResizeTrace;

typedef enum {
    HOST_WINDOW_TITLED,
    HOST_WINDOW_CLIENT_DECORATED,
    HOST_WINDOW_CLIENT_DECORATED_WITH_CONTROLS,
    HOST_WINDOW_POPUP,
} HostWindowKind;

typedef struct {
    const void *pixels;
    void *native_surface; // Borrowed until the frame completion callback.
    int32_t width, height, stride, scale;
    HostSurfaceRect surface, geometry;
    HostWindowKind kind;
    int has_alpha;
    HostFrameTiming timing;
} HostWindowFrame;

typedef struct {
    void *surface;
    int32_t width, height;
    int has_alpha;
} HostNativeSurface;

typedef enum {
    HOST_CURSOR_DEFAULT,
    HOST_CURSOR_HIDDEN,
    HOST_CURSOR_BITMAP,
} HostCursorKind;

typedef struct {
    HostCursorKind kind;
    const void *pixels; // Tightly packed BGRA, premultiplied when has_alpha is set.
    int32_t width, height;
    double logical_width, logical_height;
    int32_t hotspot_x, hotspot_y; // Logical coordinates from the top-left of the image.
    int has_alpha;
} HostPointerCursor;

typedef enum {
    HOST_CLIPBOARD_TEXT,
    HOST_CLIPBOARD_HTML,
    HOST_CLIPBOARD_RTF,
    HOST_CLIPBOARD_PNG,
    HOST_CLIPBOARD_TIFF,
    HOST_CLIPBOARD_JPEG,
    HOST_CLIPBOARD_FORMAT_COUNT,
} HostClipboardFormat;

enum {
    HOST_CLIPBOARD_MAX_BYTES = 32 * 1024 * 1024,
    HOST_CLIPBOARD_TOTAL_BYTES = 64 * 1024 * 1024,
};

typedef struct {
    void *bytes; // Non-NULL for a present representation, including empty data.
    size_t length;
} HostClipboardData;

typedef struct {
    void *ctx;
    int (*take_native_surface)(void *ctx, uint64_t token, HostNativeSurface *surface);
    void (*release_native_surface)(void *surface);
    int (*win_create)(void *ctx, uint32_t win_id, const char *title, HostWindowKind kind,
                      HostSurfaceRect surface, HostSurfaceRect geometry, HostWindowSizeLimits limits,
                      int client_close, HostWindowRelation relation);
    void (*win_set_layout)(void *ctx, uint32_t win_id, HostSurfaceRect geometry, HostWindowKind kind);
    void (*win_set_size_limits)(void *ctx, uint32_t win_id, HostWindowSizeLimits limits);
    void (*win_destroy)(void *ctx, uint32_t win_id);
    void (*win_set_title)(void *ctx, uint32_t win_id, const char *title);
    // Popup position and work area use the parent's top-left window geometry as origin.
    void (*win_place_popup)(void *ctx, uint32_t win_id, uint32_t parent_id,
                            HostSurfaceRect geometry, int grabbed, int accepts_input);
    HostSurfaceRect (*win_popup_work_area)(void *ctx, uint32_t parent_id);
    void (*win_begin_move)(void *ctx, uint32_t win_id);
    void (*win_begin_resize)(void *ctx, uint32_t win_id, uint32_t edges);
    void (*win_minimize)(void *ctx, uint32_t win_id);
    void (*win_set_maximized)(void *ctx, uint32_t win_id, int maximized);
    void (*win_set_fullscreen)(void *ctx, uint32_t win_id, int fullscreen, uint32_t display_id);
    void (*win_set_parent)(void *ctx, uint32_t win_id, HostWindowRelation relation);
    // The pixel data is valid for the duration of this call.
    void (*win_set_cursor)(void *ctx, uint32_t win_id, HostPointerCursor cursor);
    void (*win_set_text_input)(void *ctx, uint32_t win_id, HostTextInputState state);
    void (*win_set_file_drag_status)(void *ctx, uint32_t win_id, uint64_t id, HostFileDragStatus status);
    // URI list contains guest paths and is borrowed until the call returns.
    void (*win_begin_file_export)(void *ctx, uint32_t win_id, uint64_t id, const char *uri_list);
    void (*win_cancel_file_export)(void *ctx, uint32_t win_id, uint64_t id);
    // Pixels are little-endian ARGB8888 (memory order B, G, R, A) or XRGB8888 (B, G, R, X).
    // `scale` is the Wayland buffer_scale (1 or 2 for Retina HiDPI).
    // The full buffer covers `surface`. Only `geometry` defines the window's layout bounds.
    // A non-NULL tree replaces the child layers in the same presentation.
    void (*win_present_argb)(void *ctx, uint32_t win_id, const void *pixels,
                             int32_t width, int32_t height, int32_t stride, int32_t scale,
                             HostSurfaceRect surface, HostSurfaceRect geometry, HostWindowKind kind,
                             int has_alpha, HostFrameTiming timing, const HostSurfaceTree *tree);
    // The tree is borrowed during the call. Pixels remain valid until complete(read).
    // Call complete(read) exactly once, including for frames discarded before reading.
    void (*win_queue_frame)(void *ctx, uint32_t win_id, HostWindowFrame frame,
                            const HostSurfaceTree *tree, void (*complete)(void *), void *read);
    // Join outstanding pixel reads before the compositor releases its buffers.
    void (*drain_frames)(void *ctx);
    // Capture returns an owned, immutable snapshot. Presentation retains any frames it needs.
    void *(*capture_surface_argb)(void *ctx, const void *pixels,
                                  int32_t width, int32_t height, int32_t stride, int has_alpha);
    void (*release_surface_frame)(void *ctx, void *frame);
    void (*win_set_subsurfaces)(void *ctx, uint32_t win_id, HostSurfaceRect geometry,
                                HostWindowKind kind, const HostSurfaceTree *tree);
    HostSurfaceRect (*get_window_controls_area)(void *ctx);
    // Return an owned copy in primary-first order. The revision matches window location updates.
    HostDisplayOutput *(*copy_outputs)(void *ctx, size_t *count, uint64_t *revision);
    // Replace the host clipboard atomically if its external revision still matches.
    // Each input representation is borrowed for the duration of the call.
    void (*clipboard_write)(void *ctx, uint64_t revision, const HostClipboardData data[HOST_CLIPBOARD_FORMAT_COUNT]);
    // If the external clipboard changed, return its current revision and owned data for each representation.
    int (*clipboard_copy)(void *ctx, uint64_t *revision, HostClipboardData data[HOST_CLIPBOARD_FORMAT_COUNT], int *has_files);
    // A successful request takes ownership of fd and writes the staged guest file URLs.
    int (*clipboard_receive_files)(void *ctx, uint64_t revision, int copied_files, int fd);
} HostDisplayHal;

#ifdef __cplusplus
}
#endif

#endif
