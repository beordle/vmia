// Host-independent virtual framebuffer sink and input event ring buffer
// shared across every VMIA target (macOS, Linux, Windows, WebAssembly).

#include "personality/darwin/windowserver.h"
#include "core/guest.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static DarwinVirtualFrameSink ws_frame_sink = NULL;
static void *ws_frame_sink_ctx = NULL;
static char ws_frame_dump_path[512];
static char ws_e2e_dir[256];
static _Atomic uint32_t ws_current_wid = 0;
static _Atomic int32_t ws_display_scale = 2;

enum { WS_LOGICAL_CAP = 32 };
static struct {
    uint32_t wid;
    uint32_t w;
    uint32_t h;
} ws_logical_sizes[WS_LOGICAL_CAP];

static struct {
    uint32_t wid;
    int32_t screen_x;
    int32_t screen_y;
} ws_window_origins[WS_LOGICAL_CAP];

static struct {
    uint32_t wid;
    uint32_t parent_wid;
    int32_t x;
    int32_t y;
} ws_popups[WS_LOGICAL_CAP];

static atomic_flag ws_ops_lock = ATOMIC_FLAG_INIT;
static DarwinVirtualWindowOps ws_win_ops = {0};
static DarwinVirtualClipboardOps ws_clip_ops = {0};

static void ws_ops_acquire(void) {
    while (atomic_flag_test_and_set_explicit(&ws_ops_lock, memory_order_acquire)) {}
}

static void ws_ops_release(void) {
    atomic_flag_clear_explicit(&ws_ops_lock, memory_order_release);
}

void kernel_darwin_windowserver_set_sink(DarwinVirtualFrameSink sink, void *ctx) {
    ws_frame_sink = sink;
    ws_frame_sink_ctx = ctx;
}

void kernel_darwin_windowserver_set_dump_path(const char *path) {
    if (!path || !*path) {
        ws_frame_dump_path[0] = '\0';
        return;
    }
    snprintf(ws_frame_dump_path, sizeof(ws_frame_dump_path), "%s", path);
}

void kernel_darwin_windowserver_set_active_wid(uint32_t wid) {
    atomic_store_explicit(&ws_current_wid, wid, memory_order_relaxed);
}

uint32_t kernel_darwin_windowserver_active_wid(void) {
    return atomic_load_explicit(&ws_current_wid, memory_order_relaxed);
}

void kernel_darwin_windowserver_set_scale(int32_t scale) {
    if (scale < 1) scale = 1;
    if (scale > 2) scale = 2;
    atomic_store_explicit(&ws_display_scale, scale, memory_order_relaxed);
}

int32_t kernel_darwin_windowserver_scale(void) {
    int32_t s = atomic_load_explicit(&ws_display_scale, memory_order_relaxed);
    return (s >= 1 && s <= 2) ? s : 1;
}

void kernel_darwin_windowserver_set_window_logical_size(uint32_t wid, uint32_t logical_w, uint32_t logical_h) {
    if (!wid || !logical_w || !logical_h) return;
    ws_ops_acquire();
    size_t empty = WS_LOGICAL_CAP;
    for (size_t i = 0; i < WS_LOGICAL_CAP; ++i) {
        if (ws_logical_sizes[i].wid == wid) {
            ws_logical_sizes[i].w = logical_w;
            ws_logical_sizes[i].h = logical_h;
            ws_ops_release();
            return;
        }
        if (ws_logical_sizes[i].wid == 0 && empty == WS_LOGICAL_CAP) empty = i;
    }
    if (empty < WS_LOGICAL_CAP) {
        ws_logical_sizes[empty].wid = wid;
        ws_logical_sizes[empty].w = logical_w;
        ws_logical_sizes[empty].h = logical_h;
    }
    ws_ops_release();
}

static int32_t ws_infer_frame_scale(uint32_t wid, uint32_t pixel_w, uint32_t pixel_h) {
    uint32_t lw = 0, lh = 0;
    ws_ops_acquire();
    for (size_t i = 0; i < WS_LOGICAL_CAP; ++i) {
        if (ws_logical_sizes[i].wid == wid) {
            lw = ws_logical_sizes[i].w;
            lh = ws_logical_sizes[i].h;
            break;
        }
    }
    ws_ops_release();
    // Use the exact logical size registered by VMIACompositor/SkyLight first, even when
    // the host display is 1x (e.g. an external 1080p monitor), so 2x Retina IOSurfaces
    // never blow up to 2x logical size on mode switches or across monitors.
    if (lw > 0 && lh > 0) {
        if (pixel_w >= lw * 2u - 4u && pixel_h >= lh * 2u - 64u) return 2;
        return 1;
    }
    int32_t host_scale = kernel_darwin_windowserver_scale();
    if (host_scale <= 1 || (pixel_w & 1u) || (pixel_h & 1u)) return 1;
    return host_scale;
}

void kernel_darwin_windowserver_set_window_ops(const DarwinVirtualWindowOps *ops) {
    ws_ops_acquire();
    if (ops) ws_win_ops = *ops;
    else memset(&ws_win_ops, 0, sizeof(ws_win_ops));
    ws_ops_release();
}

void kernel_darwin_windowserver_notify_title(uint32_t wid, const char *title) {
    if (!title) return;
    ws_ops_acquire();
    DarwinVirtualWindowOps ops = ws_win_ops;
    ws_ops_release();
    if (ops.on_title) ops.on_title(ops.ctx, wid, title);
}

void kernel_darwin_windowserver_set_window_origin(uint32_t wid, int32_t screen_x, int32_t screen_y) {
    if (!wid) return;
    ws_ops_acquire();
    size_t empty = WS_LOGICAL_CAP;
    for (size_t i = 0; i < WS_LOGICAL_CAP; ++i) {
        if (ws_window_origins[i].wid == wid) {
            ws_window_origins[i].screen_x = screen_x;
            ws_window_origins[i].screen_y = screen_y;
            ws_ops_release();
            return;
        }
        if (ws_window_origins[i].wid == 0 && empty == WS_LOGICAL_CAP) empty = i;
    }
    if (empty < WS_LOGICAL_CAP) {
        ws_window_origins[empty].wid = wid;
        ws_window_origins[empty].screen_x = screen_x;
        ws_window_origins[empty].screen_y = screen_y;
    }
    ws_ops_release();
}

int kernel_darwin_windowserver_get_window_origin(uint32_t wid, int32_t *screen_x, int32_t *screen_y) {
    if (screen_x) *screen_x = 0;
    if (screen_y) *screen_y = 0;
    if (!wid) return 0;
    ws_ops_acquire();
    for (size_t i = 0; i < WS_LOGICAL_CAP; ++i) {
        if (ws_window_origins[i].wid == wid) {
            if (screen_x) *screen_x = ws_window_origins[i].screen_x;
            if (screen_y) *screen_y = ws_window_origins[i].screen_y;
            ws_ops_release();
            return 1;
        }
    }
    ws_ops_release();
    return 0;
}

void kernel_darwin_windowserver_set_popup(uint32_t wid, uint32_t parent_wid, int32_t x, int32_t y) {
    if (!wid) return;
    ws_ops_acquire();
    size_t empty = WS_LOGICAL_CAP;
    for (size_t i = 0; i < WS_LOGICAL_CAP; ++i) {
        if (ws_popups[i].wid == wid) {
            if (!parent_wid) {
                memset(&ws_popups[i], 0, sizeof(ws_popups[i]));
            } else {
                ws_popups[i].parent_wid = parent_wid;
                ws_popups[i].x = x;
                ws_popups[i].y = y;
            }
            ws_ops_release();
            return;
        }
        if (ws_popups[i].wid == 0 && empty == WS_LOGICAL_CAP) empty = i;
    }
    if (parent_wid && empty < WS_LOGICAL_CAP) {
        ws_popups[empty].wid = wid;
        ws_popups[empty].parent_wid = parent_wid;
        ws_popups[empty].x = x;
        ws_popups[empty].y = y;
    }
    ws_ops_release();
}

int kernel_darwin_windowserver_get_popup(uint32_t wid, uint32_t *parent_wid, int32_t *x, int32_t *y) {
    if (parent_wid) *parent_wid = 0;
    if (x) *x = 0;
    if (y) *y = 0;
    if (!wid) return 0;
    ws_ops_acquire();
    for (size_t i = 0; i < WS_LOGICAL_CAP; ++i) {
        if (ws_popups[i].wid == wid && ws_popups[i].parent_wid != 0) {
            if (parent_wid) *parent_wid = ws_popups[i].parent_wid;
            if (x) *x = ws_popups[i].x;
            if (y) *y = ws_popups[i].y;
            ws_ops_release();
            return 1;
        }
    }
    ws_ops_release();
    return 0;
}

void kernel_darwin_windowserver_notify_destroy(uint32_t wid) {
    ws_ops_acquire();
    for (size_t i = 0; i < WS_LOGICAL_CAP; ++i) {
        if (ws_window_origins[i].wid == wid) memset(&ws_window_origins[i], 0, sizeof(ws_window_origins[i]));
        if (ws_popups[i].wid == wid) memset(&ws_popups[i], 0, sizeof(ws_popups[i]));
        if (ws_logical_sizes[i].wid == wid) memset(&ws_logical_sizes[i], 0, sizeof(ws_logical_sizes[i]));
    }
    DarwinVirtualWindowOps ops = ws_win_ops;
    ws_ops_release();
    if (ops.on_destroy) ops.on_destroy(ops.ctx, wid);
}

void kernel_darwin_windowserver_notify_minimize(uint32_t wid) {
    if (!wid) return;
    ws_ops_acquire();
    DarwinVirtualWindowOps ops = ws_win_ops;
    ws_ops_release();
    if (ops.on_minimize) ops.on_minimize(ops.ctx, wid);
}

void kernel_darwin_windowserver_set_clipboard_ops(const DarwinVirtualClipboardOps *ops) {
    ws_ops_acquire();
    if (ops) ws_clip_ops = *ops;
    else memset(&ws_clip_ops, 0, sizeof(ws_clip_ops));
    ws_ops_release();
}

char *kernel_darwin_windowserver_clipboard_get(size_t *out_len) {
    if (out_len) *out_len = 0;
    ws_ops_acquire();
    DarwinVirtualClipboardOps ops = ws_clip_ops;
    ws_ops_release();
    if (!ops.get_text) return NULL;
    return ops.get_text(ops.ctx, out_len);
}

void kernel_darwin_windowserver_clipboard_set(const char *utf8, size_t len) {
    ws_ops_acquire();
    DarwinVirtualClipboardOps ops = ws_clip_ops;
    ws_ops_release();
    if (ops.set_text) ops.set_text(ops.ctx, utf8 ? utf8 : "", len);
}

int kernel_darwin_windowserver_has_frame_target(void) {
    return ws_frame_sink != NULL || ws_frame_dump_path[0] != '\0';
}

void kernel_darwin_windowserver_present_host_pixels(uint32_t window_id, uint32_t surface_id,
                                                    uint32_t width, uint32_t height,
                                                    uint32_t bytes_per_row, uint32_t pixel_format,
                                                    const void *pixels, size_t size) {
    if (!ws_frame_sink && !ws_frame_dump_path[0]) return;
    uint32_t row_bytes = bytes_per_row ? bytes_per_row : width * 4u;
    if (!pixels || !width || !height || !size || size > (64u << 20)) return;
    const unsigned char *buf = (const unsigned char *)pixels;
    uint32_t eff_wid = window_id ? window_id : kernel_darwin_windowserver_active_wid();
    int32_t eff_scale = ws_infer_frame_scale(eff_wid, width, height);
    if (ws_frame_sink)
        ws_frame_sink(ws_frame_sink_ctx, eff_wid, surface_id, width, height, row_bytes, pixel_format,
                      eff_scale, buf, size);
    if (ws_frame_dump_path[0] && row_bytes >= width * 4u && (size_t)height * row_bytes <= size) {
        static int ws_dump_has_main_win = 0;
        static int ws_dump_has_nonblack = 0;
        int is_aux = (width <= 256u || height <= 128u);
        int has_nonblack = 0;
        uint32_t y_step = height > 32u ? (height / 32u) : 1u;
        uint32_t x_step = width > 32u ? (width / 32u) : 1u;
        for (uint32_t y = 0; y < height && !has_nonblack; y += y_step) {
            const unsigned char *src = buf + (size_t)y * row_bytes;
            for (uint32_t x = 0; x < width; x += x_step) {
                if (src[x * 4 + 0] || src[x * 4 + 1] || src[x * 4 + 2]) {
                    has_nonblack = 1;
                    break;
                }
            }
        }
        int skip_dump = (ws_dump_has_main_win && is_aux) || (ws_dump_has_nonblack && !has_nonblack);
        if (!skip_dump) {
            char tmp_path[sizeof(ws_frame_dump_path) + 8];
            int use_tmp = snprintf(tmp_path, sizeof(tmp_path), "%s.tmp", ws_frame_dump_path) < (int)sizeof(tmp_path);
            const char *open_path = use_tmp ? tmp_path : ws_frame_dump_path;
            FILE *fp = fopen(open_path, "wb");
            if (!fp) {
                fprintf(stderr, "vmia: darwin-virtual-frame: cannot open %s\n", open_path);
            } else {
                fprintf(fp, "P6\n%u %u\n255\n", width, height);
                unsigned char *row = malloc((size_t)width * 3u);
                int write_ok = 0;
                if (row) {
                    write_ok = 1;
                    for (uint32_t y = 0; y < height; ++y) {
                        const unsigned char *src = buf + (size_t)y * row_bytes;
                        for (uint32_t x = 0; x < width; ++x) {
                            // BGRA ('BGRA' = 0x42475241) -> RGB
                            row[x * 3 + 0] = src[x * 4 + 2];
                            row[x * 3 + 1] = src[x * 4 + 1];
                            row[x * 3 + 2] = src[x * 4 + 0];
                        }
                        if (fwrite(row, 1, (size_t)width * 3u, fp) != (size_t)width * 3u) {
                            write_ok = 0;
                            break;
                        }
                    }
                    free(row);
                }
                if (fclose(fp) == 0 && write_ok) {
                    if (use_tmp) (void)rename(tmp_path, ws_frame_dump_path);
                    if (!is_aux) ws_dump_has_main_win = 1;
                    if (has_nonblack) ws_dump_has_nonblack = 1;
                } else if (use_tmp) {
                    (void)remove(tmp_path);
                }
            }
        }
    }
}

void kernel_darwin_windowserver_present_window(const GuestMemory *memory, uint32_t window_id,
                                               uint32_t surface_id, uint32_t width, uint32_t height,
                                               uint32_t bytes_per_row, uint32_t pixel_format,
                                               uint64_t guest_pixels_va, size_t size) {
    if (!ws_frame_sink && !ws_frame_dump_path[0]) return;
    if (!memory || !width || !height || !size || size > (64u << 20)) return;
    unsigned char *buf = malloc(size);
    if (!buf) return;
    if (guest_copy_in(memory, guest_pixels_va, buf, size)) {
        if (ws_frame_dump_path[0])
            fprintf(stderr, "vmia: darwin-virtual-frame: guest_copy_in failed va=%#llx size=%zu\n",
                    (unsigned long long)guest_pixels_va, size);
        free(buf);
        return;
    }
    kernel_darwin_windowserver_present_host_pixels(window_id, surface_id, width, height,
                                                   bytes_per_row, pixel_format, buf, size);
    free(buf);
}

void kernel_darwin_windowserver_present(const GuestMemory *memory, uint32_t surface_id,
                                        uint32_t width, uint32_t height,
                                        uint32_t bytes_per_row, uint32_t pixel_format,
                                        uint64_t guest_pixels_va, size_t size) {
    kernel_darwin_windowserver_present_window(
        memory, 0, surface_id, width, height, bytes_per_row, pixel_format, guest_pixels_va, size);
}

enum { WS_EVENT_QUEUE_CAP = 256 };
static atomic_flag ws_ev_lock = ATOMIC_FLAG_INIT;
static DarwinVirtualEvent ws_ev_ring[WS_EVENT_QUEUE_CAP];
static size_t ws_ev_head = 0;
static size_t ws_ev_tail = 0;
static size_t ws_ev_count = 0;

static void ws_ev_acquire(void) {
    while (atomic_flag_test_and_set_explicit(&ws_ev_lock, memory_order_acquire)) {}
}

static void ws_ev_release(void) {
    atomic_flag_clear_explicit(&ws_ev_lock, memory_order_release);
}

void kernel_darwin_windowserver_push_event(const DarwinVirtualEvent *event) {
    if (!event || event->kind == DARWIN_VEV_NONE) return;
    ws_ev_acquire();
    // Coalesce consecutive pointer motion/drag events for the same window so high-rate
    // trackpad motion never floods the ring buffer or drops clicks.
    if (ws_ev_count > 0 &&
        (event->kind == DARWIN_VEV_MOUSE_MOVE || event->kind == DARWIN_VEV_MOUSE_DRAG)) {
        size_t last = (ws_ev_tail + WS_EVENT_QUEUE_CAP - 1u) % WS_EVENT_QUEUE_CAP;
        if (ws_ev_ring[last].kind == event->kind && ws_ev_ring[last].win_id == event->win_id &&
            ws_ev_ring[last].button == event->button) {
            ws_ev_ring[last] = *event;
            ws_ev_release();
            return;
        }
    }
    if (ws_ev_count == WS_EVENT_QUEUE_CAP) {
        // Drop oldest event on overflow so latest input is always preserved.
        ws_ev_head = (ws_ev_head + 1u) % WS_EVENT_QUEUE_CAP;
        --ws_ev_count;
    }
    ws_ev_ring[ws_ev_tail] = *event;
    ws_ev_tail = (ws_ev_tail + 1u) % WS_EVENT_QUEUE_CAP;
    ++ws_ev_count;
    ws_ev_release();
}

int kernel_darwin_windowserver_peek_event(DarwinVirtualEvent *out) {
    if (!out) return 0;
    ws_ev_acquire();
    if (ws_ev_count == 0) {
        ws_ev_release();
        return 0;
    }
    *out = ws_ev_ring[ws_ev_head];
    ws_ev_release();
    return 1;
}

int kernel_darwin_windowserver_pop_event(DarwinVirtualEvent *out) {
    if (!out) return 0;
    ws_ev_acquire();
    if (ws_ev_count == 0) {
        ws_ev_release();
        return 0;
    }
    *out = ws_ev_ring[ws_ev_head];
    ws_ev_head = (ws_ev_head + 1u) % WS_EVENT_QUEUE_CAP;
    --ws_ev_count;
    ws_ev_release();
    return 1;
}

size_t kernel_darwin_windowserver_event_count(void) {
    ws_ev_acquire();
    size_t n = ws_ev_count;
    ws_ev_release();
    return n;
}

void kernel_darwin_windowserver_clear_events(void) {
    ws_ev_acquire();
    ws_ev_head = 0;
    ws_ev_tail = 0;
    ws_ev_count = 0;
    ws_ev_release();
}

// Parse semicolon-separated scripted events for automated GUI testing:
//   "win:WID"            -> target subsequent events at virtual window WID (0x40000000 + WID)
//   "click:X,Y"          -> MOUSE_MOVE + MOUSE_DOWN + MOUSE_UP
//   "drag:X1,Y1,X2,Y2"   -> MOUSE_MOVE + MOUSE_DOWN + MOUSE_DRAG(mid) + MOUSE_DRAG(end) + MOUSE_UP
//   "scroll:DX,DY"       -> SCROLL at last cursor position
//   "resize:W,H"         -> WINDOW_RESIZE
//   "text:UTF8"          -> TEXT_INPUT (UTF-8 decoded to Unicode codepoints, incl. CJK IME)
//   "key:MAC_KEYCODE"    -> KEY_DOWN + KEY_UP
static size_t ws_decode_utf8_cp(const char *s, uint32_t *out_cp) {
    const unsigned char *u = (const unsigned char *)s;
    if (!u[0]) return 0;
    if (u[0] < 0x80u) { *out_cp = u[0]; return 1; }
    if ((u[0] & 0xe0u) == 0xc0u && (u[1] & 0xc0u) == 0x80u) {
        *out_cp = ((uint32_t)(u[0] & 0x1fu) << 6) | (u[1] & 0x3fu);
        return 2;
    }
    if ((u[0] & 0xf0u) == 0xe0u && (u[1] & 0xc0u) == 0x80u && (u[2] & 0xc0u) == 0x80u) {
        *out_cp = ((uint32_t)(u[0] & 0x0fu) << 12) | ((uint32_t)(u[1] & 0x3fu) << 6) | (u[2] & 0x3fu);
        return 3;
    }
    if ((u[0] & 0xf8u) == 0xf0u && (u[1] & 0xc0u) == 0x80u &&
        (u[2] & 0xc0u) == 0x80u && (u[3] & 0xc0u) == 0x80u) {
        *out_cp = ((uint32_t)(u[0] & 0x07u) << 18) | ((uint32_t)(u[1] & 0x3fu) << 12) |
                  ((uint32_t)(u[2] & 0x3fu) << 6) | (u[3] & 0x3fu);
        return 4;
    }
    *out_cp = u[0];
    return 1;
}

const char *kernel_darwin_windowserver_e2e_dir(void) {
    return ws_e2e_dir[0] ? ws_e2e_dir : NULL;
}

void kernel_darwin_windowserver_script_events(const char *spec) {
    if (!spec || !*spec) return;
    if (strncmp(spec, "e2e:", 4) == 0) {
        snprintf(ws_e2e_dir, sizeof(ws_e2e_dir), "%s", spec + 4);
        return;
    }
    const char *p = spec;
    uint32_t target_win_id = 0;
    while (*p) {
        while (*p == ';' || *p == ' ') ++p;
        if (!*p) break;
        if (strncmp(p, "win:", 4) == 0) {
            p += 4;
            char *end = NULL;
            unsigned long wid = strtoul(p, &end, 0);
            if (end) p = end;
            target_win_id = wid ? (0x40000000u + (uint32_t)wid) : 0u;
        } else if (strncmp(p, "click:", 6) == 0) {
            p += 6;
            char *end = NULL;
            double x = strtod(p, &end);
            double y = 0.0;
            if (end && *end == ',') y = strtod(end + 1, &end);
            if (end) p = end;
            DarwinVirtualEvent m = {.kind = DARWIN_VEV_MOUSE_MOVE, .win_id = target_win_id, .x = x, .y = y};
            DarwinVirtualEvent d = {.kind = DARWIN_VEV_MOUSE_DOWN, .win_id = target_win_id, .x = x, .y = y, .button = 0};
            DarwinVirtualEvent u = {.kind = DARWIN_VEV_MOUSE_UP, .win_id = target_win_id, .x = x, .y = y, .button = 0};
            kernel_darwin_windowserver_push_event(&m);
            kernel_darwin_windowserver_push_event(&d);
            kernel_darwin_windowserver_push_event(&u);
        } else if (strncmp(p, "drag:", 5) == 0) {
            p += 5;
            char *end = NULL;
            double x1 = strtod(p, &end), y1 = 0.0, x2 = 0.0, y2 = 0.0;
            if (end && *end == ',') y1 = strtod(end + 1, &end);
            if (end && *end == ',') x2 = strtod(end + 1, &end);
            if (end && *end == ',') y2 = strtod(end + 1, &end);
            if (end) p = end;
            DarwinVirtualEvent m = {.kind = DARWIN_VEV_MOUSE_MOVE, .win_id = target_win_id, .x = x1, .y = y1};
            DarwinVirtualEvent d = {.kind = DARWIN_VEV_MOUSE_DOWN, .win_id = target_win_id, .x = x1, .y = y1, .button = 0};
            DarwinVirtualEvent g1 = {.kind = DARWIN_VEV_MOUSE_DRAG, .win_id = target_win_id, .x = (x1 + x2) * 0.5, .y = (y1 + y2) * 0.5, .button = 0};
            DarwinVirtualEvent g2 = {.kind = DARWIN_VEV_MOUSE_DRAG, .win_id = target_win_id, .x = x2, .y = y2, .button = 0};
            DarwinVirtualEvent u = {.kind = DARWIN_VEV_MOUSE_UP, .win_id = target_win_id, .x = x2, .y = y2, .button = 0};
            kernel_darwin_windowserver_push_event(&m);
            kernel_darwin_windowserver_push_event(&d);
            kernel_darwin_windowserver_push_event(&g1);
            kernel_darwin_windowserver_push_event(&g2);
            kernel_darwin_windowserver_push_event(&u);
        } else if (strncmp(p, "scroll:", 7) == 0) {
            p += 7;
            char *end = NULL;
            double dx = strtod(p, &end), dy = 0.0;
            if (end && *end == ',') dy = strtod(end + 1, &end);
            if (end) p = end;
            DarwinVirtualEvent s = {.kind = DARWIN_VEV_SCROLL, .win_id = target_win_id, .scroll_x = dx, .scroll_y = dy};
            kernel_darwin_windowserver_push_event(&s);
        } else if (strncmp(p, "resize:", 7) == 0) {
            p += 7;
            char *end = NULL;
            double w = strtod(p, &end), h = 0.0;
            if (end && *end == ',') h = strtod(end + 1, &end);
            if (end) p = end;
            DarwinVirtualEvent r = {.kind = DARWIN_VEV_WINDOW_RESIZE, .win_id = target_win_id, .x = w, .y = h};
            kernel_darwin_windowserver_push_event(&r);
        } else if (strncmp(p, "text:", 5) == 0) {
            p += 5;
            while (*p && *p != ';') {
                uint32_t cp = 0;
                size_t adv = ws_decode_utf8_cp(p, &cp);
                if (!adv) break;
                p += adv;
                DarwinVirtualEvent t = {.kind = DARWIN_VEV_TEXT_INPUT, .win_id = target_win_id, .unicode = cp};
                kernel_darwin_windowserver_push_event(&t);
            }
        } else if (strncmp(p, "key:", 4) == 0) {
            p += 4;
            char *end = NULL;
            unsigned long kc = strtoul(p, &end, 0);
            if (end) p = end;
            DarwinVirtualEvent d = {.kind = DARWIN_VEV_KEY_DOWN, .win_id = target_win_id, .keycode = (uint32_t)kc};
            DarwinVirtualEvent u = {.kind = DARWIN_VEV_KEY_UP, .win_id = target_win_id, .keycode = (uint32_t)kc};
            kernel_darwin_windowserver_push_event(&d);
            kernel_darwin_windowserver_push_event(&u);
        }
        while (*p && *p != ';') ++p;
    }
}
