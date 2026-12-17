// Host-independent virtual framebuffer sink and input event ring buffer
// shared across every VMIA target (macOS, Linux, Windows, WebAssembly).

#include "core/task/darwin_windowserver.h"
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

void kernel_darwin_windowserver_present(const GuestMemory *memory, uint32_t surface_id,
                                        uint32_t width, uint32_t height,
                                        uint32_t bytes_per_row, uint32_t pixel_format,
                                        uint64_t guest_pixels_va, size_t size) {
    if (!ws_frame_sink && !ws_frame_dump_path[0]) return;
    uint32_t row_bytes = bytes_per_row ? bytes_per_row : width * 4u;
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
    if (ws_frame_sink)
        ws_frame_sink(ws_frame_sink_ctx, surface_id, width, height, row_bytes, pixel_format, buf, size);
    if (ws_frame_dump_path[0] && row_bytes >= width * 4u && (size_t)height * row_bytes <= size) {
        FILE *fp = fopen(ws_frame_dump_path, "wb");
        if (!fp) {
            fprintf(stderr, "vmia: darwin-virtual-frame: cannot open %s\n", ws_frame_dump_path);
        } else {
            fprintf(fp, "P6\n%u %u\n255\n", width, height);
            unsigned char *row = malloc((size_t)width * 3u);
            if (row) {
                for (uint32_t y = 0; y < height; ++y) {
                    const unsigned char *src = buf + (size_t)y * row_bytes;
                    for (uint32_t x = 0; x < width; ++x) {
                        // BGRA ('BGRA' = 0x42475241) -> RGB
                        row[x * 3 + 0] = src[x * 4 + 2];
                        row[x * 3 + 1] = src[x * 4 + 1];
                        row[x * 3 + 2] = src[x * 4 + 0];
                    }
                    (void)fwrite(row, 1, (size_t)width * 3u, fp);
                }
                free(row);
            }
            fclose(fp);
        }
    }
    free(buf);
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
//   "click:X,Y" -> MOUSE_MOVE + MOUSE_DOWN + MOUSE_UP
//   "key:MAC_KEYCODE" -> KEY_DOWN + KEY_UP
void kernel_darwin_windowserver_script_events(const char *spec) {
    if (!spec || !*spec) return;
    const char *p = spec;
    while (*p) {
        while (*p == ';' || *p == ' ') ++p;
        if (!*p) break;
        if (strncmp(p, "click:", 6) == 0) {
            p += 6;
            char *end = NULL;
            double x = strtod(p, &end);
            double y = 0.0;
            if (end && *end == ',') y = strtod(end + 1, &end);
            if (end) p = end;
            DarwinVirtualEvent m = {.kind = DARWIN_VEV_MOUSE_MOVE, .x = x, .y = y};
            DarwinVirtualEvent d = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = x, .y = y, .button = 0};
            DarwinVirtualEvent u = {.kind = DARWIN_VEV_MOUSE_UP, .x = x, .y = y, .button = 0};
            kernel_darwin_windowserver_push_event(&m);
            kernel_darwin_windowserver_push_event(&d);
            kernel_darwin_windowserver_push_event(&u);
        } else if (strncmp(p, "key:", 4) == 0) {
            p += 4;
            char *end = NULL;
            unsigned long kc = strtoul(p, &end, 0);
            if (end) p = end;
            DarwinVirtualEvent d = {.kind = DARWIN_VEV_KEY_DOWN, .keycode = (uint32_t)kc};
            DarwinVirtualEvent u = {.kind = DARWIN_VEV_KEY_UP, .keycode = (uint32_t)kc};
            kernel_darwin_windowserver_push_event(&d);
            kernel_darwin_windowserver_push_event(&u);
        }
        while (*p && *p != ';') ++p;
    }
}
