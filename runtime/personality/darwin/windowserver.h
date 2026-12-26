#ifndef ELF_RUNTIME_CORE_TASK_DARWIN_WINDOWSERVER_H
#define ELF_RUNTIME_CORE_TASK_DARWIN_WINDOWSERVER_H

#include "personality/darwin/syscall.h"

#include <stdint.h>

struct KernelTask;

// Built-in virtual WindowServer (com.apple.windowserver.active) and CARenderServer
// (com.apple.CARenderServer) for hosts without a macOS host graphics bridge
// (Linux, Windows, Wasm, and macOS --debug darwin-portable).
void darwin_windowserver_init(DarwinWindowServer *ws);
void darwin_windowserver_release(DarwinWindowServer *ws);

uint32_t darwin_windowserver_port(DarwinAbiState *state);
uint32_t darwin_carenderserver_port(DarwinAbiState *state);

int darwin_windowserver_rpc(struct KernelTask *task, uint64_t send_address,
                            uint64_t receive_address, uint32_t local, uint32_t id,
                            uint32_t sent, uint32_t capacity);
int darwin_windowserver_notify(struct KernelTask *task, uint64_t send_address,
                               uint32_t bits, uint32_t id, uint32_t sent);

int darwin_carenderserver_rpc(struct KernelTask *task, uint64_t send_address,
                              uint64_t receive_address, uint32_t local, uint32_t id,
                              uint32_t sent, uint32_t capacity);
int darwin_carenderserver_notify(struct KernelTask *task, uint32_t server_port,
                                 uint64_t send_address, uint32_t bits,
                                 uint32_t id, uint32_t sent);

// Virtual display frame sink: receives unlocked/committed IOSurface pixel buffers
// (e.g. routed to runtime/display/ or headless frame capture) without host OS headers.
typedef void (*DarwinVirtualFrameSink)(void *ctx, uint32_t window_id, uint32_t surface_id,
                                       uint32_t width, uint32_t height,
                                       uint32_t bytes_per_row, uint32_t pixel_format,
                                       int32_t scale, const void *pixels, size_t size);
void kernel_darwin_windowserver_set_sink(DarwinVirtualFrameSink sink, void *ctx);
void kernel_darwin_windowserver_set_dump_path(const char *path);
void kernel_darwin_windowserver_set_active_wid(uint32_t wid);
uint32_t kernel_darwin_windowserver_active_wid(void);
void kernel_darwin_windowserver_set_scale(int32_t scale);
int32_t kernel_darwin_windowserver_scale(void);
void kernel_darwin_windowserver_set_window_logical_size(uint32_t wid, uint32_t logical_w, uint32_t logical_h);
void kernel_darwin_windowserver_set_window_origin(uint32_t wid, int32_t screen_x, int32_t screen_y);
int kernel_darwin_windowserver_get_window_origin(uint32_t wid, int32_t *screen_x, int32_t *screen_y);
void kernel_darwin_windowserver_set_popup(uint32_t wid, uint32_t parent_wid, int32_t x, int32_t y);
int kernel_darwin_windowserver_get_popup(uint32_t wid, uint32_t *parent_wid, int32_t *x, int32_t *y);
void kernel_darwin_windowserver_present_window(const GuestMemory *memory, uint32_t window_id,
                                               uint32_t surface_id, uint32_t width, uint32_t height,
                                               uint32_t bytes_per_row, uint32_t pixel_format,
                                               uint64_t guest_pixels_va, size_t size);
void kernel_darwin_windowserver_present(const GuestMemory *memory, uint32_t surface_id,
                                        uint32_t width, uint32_t height,
                                        uint32_t bytes_per_row, uint32_t pixel_format,
                                        uint64_t guest_pixels_va, size_t size);
int kernel_darwin_windowserver_has_frame_target(void);
void kernel_darwin_windowserver_present_host_pixels(uint32_t window_id, uint32_t surface_id,
                                                    uint32_t width, uint32_t height,
                                                    uint32_t bytes_per_row, uint32_t pixel_format,
                                                    const void *pixels, size_t size);

// Host display window metadata & lifecycle hooks (registered by runtime/display/).
typedef struct {
    void *ctx;
    void (*on_title)(void *ctx, uint32_t wid, const char *title);
    void (*on_destroy)(void *ctx, uint32_t wid);
    void (*on_minimize)(void *ctx, uint32_t wid);
} DarwinVirtualWindowOps;
void kernel_darwin_windowserver_set_window_ops(const DarwinVirtualWindowOps *ops);
void kernel_darwin_windowserver_notify_title(uint32_t wid, const char *title);
void kernel_darwin_windowserver_notify_destroy(uint32_t wid);
void kernel_darwin_windowserver_notify_minimize(uint32_t wid);

// Bidirectional host clipboard hooks (registered by runtime/display/ HostDisplayHal).
typedef struct {
    void *ctx;
    char *(*get_text)(void *ctx, size_t *out_len);
    void (*set_text)(void *ctx, const char *utf8, size_t len);
} DarwinVirtualClipboardOps;
void kernel_darwin_windowserver_set_clipboard_ops(const DarwinVirtualClipboardOps *ops);
char *kernel_darwin_windowserver_clipboard_get(size_t *out_len);
void kernel_darwin_windowserver_clipboard_set(const char *utf8, size_t len);

// Virtual WindowServer input event queue (fed by runtime/display/ HostDisplayCallbacks).
typedef enum {
    DARWIN_VEV_NONE = 0,
    DARWIN_VEV_MOUSE_MOVE = 1,
    DARWIN_VEV_MOUSE_DOWN = 2,
    DARWIN_VEV_MOUSE_UP = 3,
    DARWIN_VEV_SCROLL = 4,
    DARWIN_VEV_KEY_DOWN = 5,
    DARWIN_VEV_KEY_UP = 6,
    DARWIN_VEV_FOCUS = 7,
    DARWIN_VEV_WINDOW_CLOSE = 8,
    DARWIN_VEV_MOUSE_DRAG = 9,
    DARWIN_VEV_WINDOW_RESIZE = 10,
    DARWIN_VEV_TEXT_INPUT = 11,
    DARWIN_VEV_MAGNIFY = 12,
    DARWIN_VEV_ROTATE = 13,
    DARWIN_VEV_SMART_MAGNIFY = 14,
} DarwinVirtualEventKind;

typedef struct {
    DarwinVirtualEventKind kind;
    uint32_t win_id;
    double x;             // cursor x (or resize width for WINDOW_RESIZE)
    double y;             // cursor y (or resize height for WINDOW_RESIZE)
    double dx;            // relative mouse deltaX (or magnification / rotation degrees for gestures)
    double dy;            // relative mouse deltaY
    double scroll_x;      // horizontal scroll delta (Wayland/Linux convention)
    double scroll_y;      // vertical scroll delta (Wayland/Linux convention)
    uint32_t button;      // 0=left, 1=right, 2=middle
    uint32_t click_count; // 0=auto-detect 1..3, >=1 explicit multi-click count
    uint32_t scroll_phase;// NSEventPhase bitmask (scroll or trackpad gesture phase)
    uint32_t momentum_phase; // NSEventPhase momentum bitmask
    uint32_t keycode;     // macOS Carbon virtual keycode (kVK_*)
    uint32_t modifiers;   // DISPLAY_MOD_* bitmask
    uint32_t time_ms;
    int32_t focused;      // focus state, or resizing flag for WINDOW_RESIZE
    uint32_t unicode;     // Unicode code point (BMP) for DARWIN_VEV_TEXT_INPUT
} DarwinVirtualEvent;

void kernel_darwin_windowserver_push_event(const DarwinVirtualEvent *event);
int kernel_darwin_windowserver_peek_event(DarwinVirtualEvent *out);
int kernel_darwin_windowserver_pop_event(DarwinVirtualEvent *out);
size_t kernel_darwin_windowserver_event_count(void);
void kernel_darwin_windowserver_clear_events(void);
void kernel_darwin_windowserver_script_events(const char *spec);
const char *kernel_darwin_windowserver_e2e_dir(void);

// Poll virtual input queue and inject a wakeup Mach message onto the guest's
// SkyLight event receive port (recorded from SLSNewConnection) when events are pending.
void darwin_windowserver_poll_events(struct KernelTask *task, const DarwinHost *darwin);
void darwin_windowserver_unregister_window(DarwinWindowServer *ws, uint32_t wid);
int darwin_windowserver_has_event_port(DarwinAbiState *state);
size_t darwin_windowserver_encode_sls_event(DarwinWindowServer *ws, const DarwinVirtualEvent *ev, uint32_t wid, uint32_t cid,
                                            uint64_t time_ns, unsigned char out[248]);

#endif
