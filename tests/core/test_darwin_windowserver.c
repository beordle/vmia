// Headless virtual WindowServer input/focus/queue state-machine tests.
// Exercises eventNumber pairing, 120Hz pointer coalescing without dropping clicks,
// focus event TLV encoding, and scripted input transitions.

#include "abi/darwin/iokit.h"
#include "check.h"
#include "personality/darwin/windowserver.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t sls_type;
    uint32_t wid;
    uint32_t cid;
    uint32_t flags;
    uint32_t keycode;
    uint32_t char_code;
    uint32_t ev_num;
    uint32_t click_state;
    uint32_t button;
    int32_t delta_x, delta_y;
    uint32_t scroll_phase, momentum_phase;
    uint32_t gesture_phase;
    float gesture_val;
    float sx, sy;
    float wx, wy;
    int has_ev_num;
    int has_screen_pt;
    int has_win_pt;
} DecodedSlsEvent;

static uint32_t read_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

static float read_be_f32(const unsigned char *p) {
    uint32_t u = read_be32(p);
    float f = 0.0f;
    memcpy(&f, &u, sizeof(f));
    return f;
}

static int decode_sls_tlv(const unsigned char *buf, size_t len, DecodedSlsEvent *out) {
    memset(out, 0, sizeof(*out));
    if (len < 4) return 0;
    if (read_be32(buf) != 2u) return 0;
    size_t off = 4;
    while (off + 4 <= len) {
        uint8_t count = buf[off + 1];
        uint8_t kind = buf[off + 2];
        uint8_t field = buf[off + 3];
        off += 4;
        if (kind == 0x40 && count == 1) {
            if (off + 4 > len) return 0;
            uint32_t v = read_be32(buf + off);
            if (field == 0x37) out->sls_type = v;
            else if (field == 0x33) out->wid = v;
            else if (field == 0x34) out->cid = v;
            else if (field == 0x3b) out->flags = v;
            else if (field == 0x09) out->keycode = v;
            else if (field == 0x4d) out->char_code = v;
            else if (field == 0x00) { out->ev_num = v; out->has_ev_num = 1; }
            else if (field == 0x01) out->click_state = v;
            else if (field == 0x03) out->button = v;
            else if (field == 0x04) out->delta_x = (int32_t)v;
            else if (field == 0x05) out->delta_y = (int32_t)v;
            else if (field == 0x63) out->scroll_phase = v;
            else if (field == 0x7b) out->momentum_phase = v;
            else if (field == 0x6e) out->gesture_phase = v;
            else if (field == 0x71) memcpy(&out->gesture_val, &v, sizeof(out->gesture_val));
            off += 4;
        } else if (kind == 0x00 && count == 1) {
            if (off + 8 > len) return 0;
            off += 8;
        } else if (kind == 0xc0 && count == 2) {
            if (off + 8 > len) return 0;
            float x = read_be_f32(buf + off);
            float y = read_be_f32(buf + off + 4);
            if (field == 0x38) { out->sx = x; out->sy = y; out->has_screen_pt = 1; }
            else if (field == 0x39) { out->wx = x; out->wy = y; out->has_win_pt = 1; }
            off += 8;
        } else {
            return 0;
        }
    }
    return off == len;
}

static DarwinWindowServer window_server;

static void test_click_event_number_pairing(void) {
    unsigned char raw[248];
    DecodedSlsEvent d1 = {0}, g1 = {0}, u1 = {0}, d2 = {0}, u2 = {0};

    DarwinVirtualEvent ev_down = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 42.0, .y = 215.0, .button = 0};
    DarwinVirtualEvent ev_drag = {.kind = DARWIN_VEV_MOUSE_DRAG, .x = 44.0, .y = 216.0, .button = 0};
    DarwinVirtualEvent ev_up = {.kind = DARWIN_VEV_MOUSE_UP, .x = 44.0, .y = 216.0, .button = 0};

    size_t n = darwin_windowserver_encode_sls_event(&window_server, &ev_down, 1000, 0x564d, 1000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &d1));
    CHECK_EQ(d1.sls_type, 1);
    CHECK_EQ(d1.wid, 1000);
    CHECK_EQ(d1.has_ev_num, 1);
    CHECK_EQ(d1.click_state, 1);
    CHECK(fabsf(d1.wx - 42.0f) < 0.01f && fabsf(d1.wy - 215.0f) < 0.01f);

    n = darwin_windowserver_encode_sls_event(&window_server, &ev_drag, 1000, 0x564d, 2000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &g1));
    CHECK_EQ(g1.sls_type, 6);
    CHECK_EQ(g1.ev_num, d1.ev_num);

    n = darwin_windowserver_encode_sls_event(&window_server, &ev_up, 1000, 0x564d, 3000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &u1));
    CHECK_EQ(u1.sls_type, 2);
    // Regression: mouseDown / mouseDrag / mouseUp must share the exact same eventNumber.
    CHECK_EQ(u1.ev_num, d1.ev_num);

    // Next click must advance eventNumber by +1 and again match its mouseUp.
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_down, 1000, 0x564d, 4000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &d2));
    CHECK_EQ(d2.ev_num, d1.ev_num + 1u);

    n = darwin_windowserver_encode_sls_event(&window_server, &ev_up, 1000, 0x564d, 5000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &u2));
    CHECK_EQ(u2.ev_num, d2.ev_num);
}

static void test_motion_coalescing_preserves_clicks(void) {
    kernel_darwin_windowserver_clear_events();
    CHECK_EQ(kernel_darwin_windowserver_event_count(), 0);

    DarwinVirtualEvent down = {.kind = DARWIN_VEV_MOUSE_DOWN, .win_id = 0x400003e8u, .x = 42.0, .y = 215.0};
    kernel_darwin_windowserver_push_event(&down);

    // Flood 500 high-rate pointer motion events (well above ring capacity 128).
    for (int i = 0; i < 500; ++i) {
        DarwinVirtualEvent mv = {
            .kind = DARWIN_VEV_MOUSE_MOVE,
            .win_id = 0x400003e8u,
            .x = (double)(10 + i),
            .y = (double)(20 + i),
            .time_ms = (uint32_t)(100 + i),
        };
        kernel_darwin_windowserver_push_event(&mv);
    }

    DarwinVirtualEvent up = {.kind = DARWIN_VEV_MOUSE_UP, .win_id = 0x400003e8u, .x = 42.0, .y = 215.0};
    kernel_darwin_windowserver_push_event(&up);

    // All 500 motion events must coalesce into 1 slot, preserving DOWN and UP.
    CHECK_EQ(kernel_darwin_windowserver_event_count(), 3);

    DarwinVirtualEvent out = {0};
    CHECK_EQ(kernel_darwin_windowserver_pop_event(&out), 1);
    CHECK_EQ(out.kind, DARWIN_VEV_MOUSE_DOWN);

    CHECK_EQ(kernel_darwin_windowserver_pop_event(&out), 1);
    CHECK_EQ(out.kind, DARWIN_VEV_MOUSE_MOVE);
    CHECK(fabs(out.x - 509.0) < 0.01 && fabs(out.y - 519.0) < 0.01);

    CHECK_EQ(kernel_darwin_windowserver_pop_event(&out), 1);
    CHECK_EQ(out.kind, DARWIN_VEV_MOUSE_UP);
    CHECK_EQ(kernel_darwin_windowserver_event_count(), 0);
}

static void test_focus_event_encoding(void) {
    unsigned char raw[248];
    DecodedSlsEvent f_on = {0}, f_off = {0};

    DarwinVirtualEvent gain = {.kind = DARWIN_VEV_FOCUS, .focused = 1};
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &gain, 1000, 0x564d, 100, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &f_on));
    CHECK_EQ(f_on.sls_type, 15);
    CHECK(f_on.has_screen_pt && f_on.has_win_pt);
    CHECK(fabsf(f_on.sx - (-1000.0f)) < 0.01f && fabsf(f_on.sy - 1.0f) < 0.01f);
    CHECK(fabsf(f_on.wx - (-1000.0f)) < 0.01f && fabsf(f_on.wy - 1.0f) < 0.01f);

    DarwinVirtualEvent loss = {.kind = DARWIN_VEV_FOCUS, .focused = 0};
    n = darwin_windowserver_encode_sls_event(&window_server, &loss, 1000, 0x564d, 200, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &f_off));
    CHECK_EQ(f_off.sls_type, 15);
    CHECK(fabsf(f_off.sx - (-1000.0f)) < 0.01f && fabsf(f_off.sy - 0.0f) < 0.01f);
    CHECK(fabsf(f_off.wx - (-1000.0f)) < 0.01f && fabsf(f_off.wy - 0.0f) < 0.01f);
}

static void test_script_events_state_machine(void) {
    kernel_darwin_windowserver_clear_events();
    kernel_darwin_windowserver_script_events("click:42,215;key:0x24;scroll:0,-5;resize:300,500");

    DarwinVirtualEvent ev = {0};
    // click:42,215 -> MOVE, DOWN, UP
    CHECK_EQ(kernel_darwin_windowserver_pop_event(&ev), 1);
    CHECK_EQ(ev.kind, DARWIN_VEV_MOUSE_MOVE);
    CHECK(fabs(ev.x - 42.0) < 0.01 && fabs(ev.y - 215.0) < 0.01);

    CHECK_EQ(kernel_darwin_windowserver_pop_event(&ev), 1);
    CHECK_EQ(ev.kind, DARWIN_VEV_MOUSE_DOWN);

    CHECK_EQ(kernel_darwin_windowserver_pop_event(&ev), 1);
    CHECK_EQ(ev.kind, DARWIN_VEV_MOUSE_UP);

    // key:0x24 -> KEY_DOWN, KEY_UP
    CHECK_EQ(kernel_darwin_windowserver_pop_event(&ev), 1);
    CHECK_EQ(ev.kind, DARWIN_VEV_KEY_DOWN);
    CHECK_EQ(ev.keycode, 0x24);

    CHECK_EQ(kernel_darwin_windowserver_pop_event(&ev), 1);
    CHECK_EQ(ev.kind, DARWIN_VEV_KEY_UP);
    CHECK_EQ(ev.keycode, 0x24);

    // scroll:0,-5 -> SCROLL
    CHECK_EQ(kernel_darwin_windowserver_pop_event(&ev), 1);
    CHECK_EQ(ev.kind, DARWIN_VEV_SCROLL);
    CHECK(fabs(ev.scroll_y - (-5.0)) < 0.01);

    // resize:300,500 -> WINDOW_RESIZE
    CHECK_EQ(kernel_darwin_windowserver_pop_event(&ev), 1);
    CHECK_EQ(ev.kind, DARWIN_VEV_WINDOW_RESIZE);
    CHECK(fabs(ev.x - 300.0) < 0.01 && fabs(ev.y - 500.0) < 0.01);

    CHECK_EQ(kernel_darwin_windowserver_event_count(), 0);
}

static void test_retina_scale_default(void) {
    CHECK_EQ(kernel_darwin_windowserver_scale(), 2);
    kernel_darwin_windowserver_set_scale(1);
    CHECK_EQ(kernel_darwin_windowserver_scale(), 1);
    kernel_darwin_windowserver_set_scale(2);
    CHECK_EQ(kernel_darwin_windowserver_scale(), 2);
}

static int32_t g_last_sink_scale = 0;
static uint32_t g_last_sink_wid = 0;
static uint32_t g_last_sink_w = 0, g_last_sink_h = 0;
static void test_sink_cb(void *ctx, uint32_t window_id, uint32_t surface_id,
                         uint32_t width, uint32_t height, uint32_t bpr,
                         uint32_t pixel_format, int32_t scale,
                         const void *pixels, size_t size) {
    (void)ctx; (void)surface_id; (void)bpr;
    (void)pixel_format; (void)pixels; (void)size;
    g_last_sink_wid = window_id;
    g_last_sink_scale = scale;
    g_last_sink_w = width;
    g_last_sink_h = height;
}

static void test_multi_window_scale_and_resize_state_machine(void) {
    static unsigned char pixels[1160 * 816 * 4] __attribute__((aligned(4096)));
    uint64_t base = (uint64_t)(uintptr_t)pixels;
    GuestRegion region = {
        .start = {base},
        .size = sizeof(pixels),
        .permissions = GUEST_READ | GUEST_WRITE,
    };
    GuestMemory mem = {.regions = &region, .region_count = 1, .page_size = 4096};
    kernel_darwin_windowserver_set_scale(2);
    kernel_darwin_windowserver_set_sink(test_sink_cb, NULL);

    // 1. Basic mode: wid=1000 logical 230x408, Retina 460x816 -> scale=2.
    kernel_darwin_windowserver_set_window_logical_size(1000, 230, 408);
    g_last_sink_scale = 0;
    kernel_darwin_windowserver_present_window(&mem, 1000, 1, 460, 816, 460 * 4, 0x42475241u,
                                              base, 460 * 816 * 4);
    CHECK_EQ(g_last_sink_scale, 2);

    // 2. Explicit 1x IOSurface (230x408 pixels for 230x408 logical) -> scale=1.
    g_last_sink_scale = 0;
    kernel_darwin_windowserver_present_window(&mem, 1000, 1, 230, 408, 230 * 4, 0x42475241u,
                                              base, 230 * 408 * 4);
    CHECK_EQ(g_last_sink_scale, 1);

    // 3. Secondary/menu window (wid=1001) without registered logical size:
    //    must preserve host_scale=2 instead of blowing up 460x816 to 1x.
    g_last_sink_scale = 0;
    kernel_darwin_windowserver_present_window(&mem, 1001, 2, 460, 816, 460 * 4, 0x42475241u,
                                              base, 460 * 816 * 4);
    CHECK_EQ(g_last_sink_scale, 2);
    CHECK_EQ(g_last_sink_w, 460);
    CHECK_EQ(g_last_sink_h, 816);

    // 4. Scientific mode resize: wid=1000 logical 580x408, Retina 1160x816 -> scale=2.
    kernel_darwin_windowserver_set_window_logical_size(1000, 580, 408);
    g_last_sink_scale = 0;
    kernel_darwin_windowserver_present_window(&mem, 1000, 3, 1160, 816, 1160 * 4, 0x42475241u,
                                              base, 1160 * 816 * 4);
    CHECK_EQ(g_last_sink_scale, 2);
    CHECK_EQ(g_last_sink_w, 1160);
    CHECK_EQ(g_last_sink_h, 816);

    kernel_darwin_windowserver_set_sink(NULL, NULL);
}

static void test_drag_coalescing_and_button_types(void) {
    kernel_darwin_windowserver_clear_events();

    // Drag sequence: 50 consecutive LEFT drags coalesce to 1 with latest coords.
    DarwinVirtualEvent down = {.kind = DARWIN_VEV_MOUSE_DOWN, .win_id = 0x400003e8u, .x = 10.0, .y = 10.0, .button = 0};
    kernel_darwin_windowserver_push_event(&down);
    for (int i = 0; i < 50; ++i) {
        DarwinVirtualEvent dr = {.kind = DARWIN_VEV_MOUSE_DRAG, .win_id = 0x400003e8u,
                                 .x = 10.0 + i, .y = 10.0 + i, .button = 0};
        kernel_darwin_windowserver_push_event(&dr);
    }
    DarwinVirtualEvent up = {.kind = DARWIN_VEV_MOUSE_UP, .win_id = 0x400003e8u, .x = 59.0, .y = 59.0, .button = 0};
    kernel_darwin_windowserver_push_event(&up);
    CHECK_EQ(kernel_darwin_windowserver_event_count(), 3);

    DarwinVirtualEvent e0 = {0}, e1 = {0}, e2 = {0};
    CHECK_EQ(kernel_darwin_windowserver_pop_event(&e0), 1);
    CHECK_EQ(kernel_darwin_windowserver_pop_event(&e1), 1);
    CHECK_EQ(kernel_darwin_windowserver_pop_event(&e2), 1);
    CHECK_EQ(e0.kind, DARWIN_VEV_MOUSE_DOWN);
    CHECK_EQ(e1.kind, DARWIN_VEV_MOUSE_DRAG);
    CHECK(fabs(e1.x - 59.0) < 0.01 && fabs(e1.y - 59.0) < 0.01);
    CHECK_EQ(e2.kind, DARWIN_VEV_MOUSE_UP);

    // Right and middle button SLS types + eventNumber pairing.
    unsigned char raw[248];
    DecodedSlsEvent rd = {0}, ru = {0}, md = {0}, mu = {0};
    DarwinVirtualEvent rdown = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 20.0, .y = 30.0, .button = 1};
    DarwinVirtualEvent rup = {.kind = DARWIN_VEV_MOUSE_UP, .x = 20.0, .y = 30.0, .button = 1};
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &rdown, 1000, 0x564d, 10, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &rd));
    CHECK_EQ(rd.sls_type, 3);
    CHECK_EQ(rd.button, 1);
    n = darwin_windowserver_encode_sls_event(&window_server, &rup, 1000, 0x564d, 20, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &ru));
    CHECK_EQ(ru.sls_type, 4);
    CHECK_EQ(ru.ev_num, rd.ev_num);

    DarwinVirtualEvent mdown = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 20.0, .y = 30.0, .button = 2};
    DarwinVirtualEvent mup = {.kind = DARWIN_VEV_MOUSE_UP, .x = 20.0, .y = 30.0, .button = 2};
    n = darwin_windowserver_encode_sls_event(&window_server, &mdown, 1000, 0x564d, 30, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &md));
    CHECK_EQ(md.sls_type, 25);
    CHECK_EQ(md.button, 2);
    n = darwin_windowserver_encode_sls_event(&window_server, &mup, 1000, 0x564d, 40, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &mu));
    CHECK_EQ(mu.sls_type, 26);
    CHECK_EQ(mu.ev_num, md.ev_num);
}

static void test_modifier_shortcuts_and_window_close(void) {
    unsigned char raw[248];
    DecodedSlsEvent cmd2 = {0}, close_ev = {0};

    // Cmd+2 (Scientific Calculator mode shortcut): DISPLAY_MOD_META (1<<6) -> 0x100000
    DarwinVirtualEvent ev_cmd2 = {
        .kind = DARWIN_VEV_KEY_DOWN,
        .keycode = 0x13u, // kVK_ANSI_2
        .modifiers = (1u << 6),
    };
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &ev_cmd2, 1000, 0x564d, 100, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &cmd2));
    CHECK_EQ(cmd2.sls_type, 10);
    CHECK_EQ(cmd2.keycode, 0x13u);
    CHECK((cmd2.flags & 0x100000u) != 0);

    // DARWIN_VEV_WINDOW_CLOSE encodes Cmd+W (kVK_ANSI_W = 0x0d, Command flag 0x100000).
    DarwinVirtualEvent ev_close = {.kind = DARWIN_VEV_WINDOW_CLOSE};
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_close, 1000, 0x564d, 200, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &close_ev));
    CHECK_EQ(close_ev.sls_type, 10);
    CHECK_EQ(close_ev.keycode, 0x0du);
    CHECK((close_ev.flags & 0x100000u) != 0);
}

static uint32_t g_last_destroyed_wid = 0;
static uint32_t g_last_minimized_wid = 0;
static void test_on_destroy_cb(void *ctx, uint32_t wid) {
    (void)ctx;
    g_last_destroyed_wid = wid;
}
static void test_on_minimize_cb(void *ctx, uint32_t wid) {
    (void)ctx;
    g_last_minimized_wid = wid;
}

static void test_explicit_wid_isolation_and_popup_lifecycle(void) {
    static unsigned char pixels[460 * 816 * 4] __attribute__((aligned(4096)));
    uint64_t base = (uint64_t)(uintptr_t)pixels;
    GuestRegion region = {
        .start = {base},
        .size = sizeof(pixels),
        .permissions = GUEST_READ | GUEST_WRITE,
    };
    GuestMemory mem = {.regions = &region, .region_count = 1, .page_size = 4096};
    kernel_darwin_windowserver_set_scale(2);
    kernel_darwin_windowserver_set_sink(test_sink_cb, NULL);
    DarwinVirtualWindowOps wops = {.on_destroy = test_on_destroy_cb, .on_minimize = test_on_minimize_cb};
    kernel_darwin_windowserver_set_window_ops(&wops);

    // Register main window 1000 and popup menu 1001; switch active_wid to 1001.
    kernel_darwin_windowserver_set_window_logical_size(1000, 230, 408);
    kernel_darwin_windowserver_set_active_wid(1001);
    kernel_darwin_windowserver_set_popup(1001, 1000, 140, 48);

    // Presenting main window with explicit window_id=1000 must stay on wid=1000
    // (must NOT duplicate into active_wid=1001).
    g_last_sink_wid = 0;
    kernel_darwin_windowserver_present_window(&mem, 1000, 1, 460, 816, 460 * 4, 0x42475241u,
                                              base, 460 * 816 * 4);
    CHECK_EQ(g_last_sink_wid, 1000);
    CHECK_EQ(g_last_sink_scale, 2);

    // Presenting popup menu with explicit window_id=1001 routes to wid=1001 at 2x scale.
    g_last_sink_wid = 0;
    kernel_darwin_windowserver_present_window(&mem, 1001, 2, 320, 360, 320 * 4, 0x42475241u,
                                              base, 320 * 360 * 4);
    CHECK_EQ(g_last_sink_wid, 1001);
    CHECK_EQ(g_last_sink_scale, 2);

    // Popup metadata get/update (including signed negative X) + destroy cleanup.
    uint32_t parent = 0;
    int32_t px = 0, py = 0;
    CHECK_EQ(kernel_darwin_windowserver_get_popup(1001, &parent, &px, &py), 1);
    CHECK_EQ(parent, 1000);
    CHECK_EQ(px, 140);
    CHECK_EQ(py, 48);

    kernel_darwin_windowserver_set_popup(1001, 1000, -16, 52);
    CHECK_EQ(kernel_darwin_windowserver_get_popup(1001, &parent, &px, &py), 1);
    CHECK_EQ(parent, 1000);
    CHECK_EQ(px, -16);
    CHECK_EQ(py, 52);

    g_last_minimized_wid = 0;
    kernel_darwin_windowserver_notify_minimize(1000);
    CHECK_EQ(g_last_minimized_wid, 1000);

    g_last_destroyed_wid = 0;
    kernel_darwin_windowserver_notify_destroy(1001);
    CHECK_EQ(g_last_destroyed_wid, 1001);
    CHECK_EQ(kernel_darwin_windowserver_get_popup(1001, &parent, &px, &py), 0);

    kernel_darwin_windowserver_set_window_ops(NULL);
    kernel_darwin_windowserver_set_sink(NULL, NULL);
}

static size_t append_u32_le(uint8_t *buf, size_t off, uint32_t v) {
    memcpy(buf + off, &v, 4);
    return off + 4;
}

static size_t append_io_kv_u32(uint8_t *buf, size_t off, const char *key, uint32_t val, int is_last) {
    enum { IO_SYMBOL = 0x08000000u, IO_NUMBER = 0x04000000u, IO_END = 0x80000000u };
    uint32_t klen = (uint32_t)strlen(key) + 1u;
    off = append_u32_le(buf, off, IO_SYMBOL | klen);
    memcpy(buf + off, key, klen);
    off += (klen + 3u) & ~3u;
    off = append_u32_le(buf, off, (is_last ? IO_END : 0u) | IO_NUMBER | 32u);
    off = append_u32_le(buf, off, val);
    off = append_u32_le(buf, off, 0);
    return off;
}

static void test_surface_layout_vmia_window_keys(void) {
    enum { IO_SIG = 0x000000d3u, IO_DICT = 0x01000000u, IO_END = 0x80000000u };
    uint8_t blob[512];
    memset(blob, 0, sizeof(blob));
    size_t off = 0;
    off = append_u32_le(blob, off, IO_SIG);
    off = append_u32_le(blob, off, IO_END | IO_DICT | 12u);
    off = append_io_kv_u32(blob, off, "IOSurfaceWidth", 320, 0);
    off = append_io_kv_u32(blob, off, "IOSurfaceHeight", 360, 0);
    off = append_io_kv_u32(blob, off, "IOSurfaceBytesPerElement", 4, 0);
    off = append_io_kv_u32(blob, off, "IOSurfaceBytesPerRow", 1280, 0);
    off = append_io_kv_u32(blob, off, "IOSurfaceAllocSize", 1280u * 360u, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePixelFormat", 0x42475241u, 0);
    off = append_io_kv_u32(blob, off, "VMIAWindowID", 1001, 0);
    off = append_io_kv_u32(blob, off, "VMIAScreenX", 182, 0);
    off = append_io_kv_u32(blob, off, "VMIAScreenY", 82, 0);
    off = append_io_kv_u32(blob, off, "VMIAPopupParent", 1000, 0);
    off = append_io_kv_u32(blob, off, "VMIAPopupX", (uint32_t)(int32_t)-24, 0);
    off = append_io_kv_u32(blob, off, "VMIAPopupY", 48, 1);

    DarwinSurfaceLayout layout = {0};
    uint32_t kr = darwin_iokit_surface_layout(blob, off, 4096, &layout);
    CHECK_EQ(kr, 0);
    CHECK_EQ(layout.width, 320);
    CHECK_EQ(layout.height, 360);
    CHECK_EQ(layout.window_id, 1001);
    CHECK_EQ(layout.screen_x, 182);
    CHECK_EQ(layout.screen_y, 82);
    CHECK_EQ(layout.popup_parent_wid, 1000);
    CHECK_EQ(layout.popup_x, -24);
    CHECK_EQ(layout.popup_y, 48);
}

static size_t append_io_kv_str(uint8_t *buf, size_t off, const char *key, const char *val, int is_last) {
    enum { IO_SYMBOL = 0x08000000u, IO_STRING = 0x09000000u, IO_END = 0x80000000u };
    uint32_t klen = (uint32_t)strlen(key) + 1u;
    off = append_u32_le(buf, off, IO_SYMBOL | klen);
    memcpy(buf + off, key, klen);
    off += (klen + 3u) & ~3u;
    uint32_t vlen = (uint32_t)strlen(val) + 1u;
    off = append_u32_le(buf, off, (is_last ? IO_END : 0u) | IO_STRING | vlen);
    memcpy(buf + off, val, vlen);
    off += (vlen + 3u) & ~3u;
    return off;
}

static void test_surface_layout_planar_hevc_x420(void) {
    enum {
        IO_SIG = 0x000000d3u,
        IO_DICT = 0x01000000u,
        IO_ARRAY = 0x02000000u,
        IO_SYMBOL = 0x08000000u,
        IO_END = 0x80000000u,
    };
    uint8_t blob[1024];
    memset(blob, 0, sizeof(blob));
    size_t off = 0;
    off = append_u32_le(blob, off, IO_SIG);
    // 7 top-level keys: Width, Height, BytesPerRow, AllocSize, PixelFormat, Name (STRING), PlaneInfo (ARRAY)
    off = append_u32_le(blob, off, IO_END | IO_DICT | 7u);
    off = append_io_kv_u32(blob, off, "IOSurfaceWidth", 3840, 0);
    off = append_io_kv_u32(blob, off, "IOSurfaceHeight", 2160, 0);
    off = append_io_kv_u32(blob, off, "IOSurfaceBytesPerRow", 12804, 0);
    off = append_io_kv_u32(blob, off, "IOSurfaceAllocSize", 27656704, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePixelFormat", 0x78343230u /* 'x420' */, 0);
    off = append_io_kv_str(blob, off, "IOSurfaceName", "VCPHEVC-4K", 0);

    const char *pikey = "IOSurfacePlaneInfo";
    uint32_t pklen = (uint32_t)strlen(pikey) + 1u;
    off = append_u32_le(blob, off, IO_SYMBOL | pklen);
    memcpy(blob + off, pikey, pklen);
    off += (pklen + 3u) & ~3u;
    off = append_u32_le(blob, off, IO_END | IO_ARRAY | 2u);

    // Plane 0: Y 10-bit (3840x2160, bpe=2, bpr=7680, offset=0, size=16588800)
    off = append_u32_le(blob, off, IO_DICT | 7u);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneWidth", 3840, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneHeight", 2160, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneBytesPerElement", 2, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneElementWidth", 1, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneBytesPerRow", 7680, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneOffset", 0, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneSize", 16588800, 1);

    // Plane 1: CbCr 10-bit (1920x1080, bpe=4, bpr=7680, offset=16588800, size=8294400)
    off = append_u32_le(blob, off, IO_END | IO_DICT | 7u);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneWidth", 1920, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneHeight", 1080, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneBytesPerElement", 4, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneElementHeight", 1, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneBytesPerRow", 7680, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneOffset", 16588800, 0);
    off = append_io_kv_u32(blob, off, "IOSurfacePlaneSize", 8294400, 1);

    DarwinSurfaceLayout layout = {0};
    uint32_t kr = darwin_iokit_surface_layout(blob, off, 4096, &layout);
    CHECK_EQ(kr, 0);
    CHECK_EQ(layout.width, 3840);
    CHECK_EQ(layout.height, 2160);
    CHECK_EQ(layout.pixel_format, 0x78343230u);
    CHECK_EQ(layout.plane_count, 2);
    CHECK_EQ(layout.planes[0].width, 3840);
    CHECK_EQ(layout.planes[0].bytes_per_row, 7680);
    CHECK_EQ(layout.planes[1].width, 1920);
    CHECK_EQ(layout.planes[1].offset, 16588800);
    CHECK(layout.size >= 27656704u);
}

static void test_text_input_and_keypad_encoding(void) {
    unsigned char raw[248];
    DecodedSlsEvent dec = {0};

    // Text input '7', '+', '.', and non-ASCII '中' must NOT send keycode=0 (kVK_ANSI_A).
    DarwinVirtualEvent ev7 = {.kind = DARWIN_VEV_TEXT_INPUT, .unicode = '7'};
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &ev7, 1000, 0x564d, 100, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 10);
    CHECK_EQ(dec.keycode, 0x1au);
    CHECK_EQ(dec.char_code, '7');

    DarwinVirtualEvent ev_plus = {.kind = DARWIN_VEV_TEXT_INPUT, .unicode = '+'};
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_plus, 1000, 0x564d, 110, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.keycode, 0x18u);
    CHECK_EQ(dec.char_code, '+');

    DarwinVirtualEvent ev_dot = {.kind = DARWIN_VEV_TEXT_INPUT, .unicode = '.'};
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_dot, 1000, 0x564d, 120, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.keycode, 0x2fu);
    CHECK_EQ(dec.char_code, '.');

    DarwinVirtualEvent ev_cjk = {.kind = DARWIN_VEV_TEXT_INPUT, .unicode = 0x4e2du};
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_cjk, 1000, 0x564d, 130, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.keycode, 0xffu);
    CHECK_EQ(dec.char_code, 0x4e2du);

    // Keypad keys map to ASCII characters cleanly.
    DarwinVirtualEvent kp7 = {.kind = DARWIN_VEV_KEY_DOWN, .keycode = 0x59u};
    n = darwin_windowserver_encode_sls_event(&window_server, &kp7, 1000, 0x564d, 140, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.char_code, '7');

    DarwinVirtualEvent kp_plus = {.kind = DARWIN_VEV_KEY_DOWN, .keycode = 0x45u};
    n = darwin_windowserver_encode_sls_event(&window_server, &kp_plus, 1000, 0x564d, 150, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.char_code, '+');
}

static void test_window_resize_sentinel_encoding(void) {
    unsigned char raw[248];
    DecodedSlsEvent dec = {0};
    DarwinVirtualEvent ev_res = {
        .kind = DARWIN_VEV_WINDOW_RESIZE,
        .x = 580.0,
        .y = 408.0,
        .focused = 1,
    };
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &ev_res, 1000, 0x564d, 200, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 15);
    CHECK(dec.has_screen_pt && fabsf(dec.sx - (-2000.0f)) < 0.01f && fabsf(dec.sy - 1.0f) < 0.01f);
    CHECK(dec.has_win_pt && fabsf(dec.wx - 580.0f) < 0.01f && fabsf(dec.wy - 408.0f) < 0.01f);
}

static void test_popup_click_screen_origin_and_unregister(void) {
    unsigned char raw[248];
    DecodedSlsEvent dec = {0};

    kernel_darwin_windowserver_set_active_wid(1001);
    kernel_darwin_windowserver_set_popup(1001, 1000, 140, 50);

    // Click at window-local (40, 60) inside popup wid=1001 at (140, 50):
    // screen location (0x38) must be (180, 110), window location (0x39) must be (40, 60).
    DarwinVirtualEvent ev_pop = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 40.0, .y = 60.0, .button = 0};
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &ev_pop, 1001, 0x564d, 300, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.wid, 1001);
    CHECK(dec.has_screen_pt && fabsf(dec.sx - 180.0f) < 0.01f && fabsf(dec.sy - 110.0f) < 0.01f);
    CHECK(dec.has_win_pt && fabsf(dec.wx - 40.0f) < 0.01f && fabsf(dec.wy - 60.0f) < 0.01f);

    // Click at (40, 60) on normal window wid=1000: screen location equals (40, 60) with zero offset.
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_pop, 1000, 0x564d, 310, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.wid, 1000);
    CHECK(dec.has_screen_pt && fabsf(dec.sx - 40.0f) < 0.01f && fabsf(dec.sy - 60.0f) < 0.01f);

    // Explicit screen origin (Single Source of Truth): normal window at (0, 34) under menu bar,
    // popup menu at (182, 82). Both encode exact virtual-screen top-left coordinates.
    kernel_darwin_windowserver_set_window_origin(1000, 0, 34);
    kernel_darwin_windowserver_set_window_origin(1001, 182, 82);
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_pop, 1000, 0x564d, 320, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK(dec.has_screen_pt && fabsf(dec.sx - 40.0f) < 0.01f && fabsf(dec.sy - 94.0f) < 0.01f);
    CHECK(dec.has_win_pt && fabsf(dec.wx - 40.0f) < 0.01f && fabsf(dec.wy - 60.0f) < 0.01f);

    n = darwin_windowserver_encode_sls_event(&window_server, &ev_pop, 1001, 0x564d, 330, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK(dec.has_screen_pt && fabsf(dec.sx - 222.0f) < 0.01f && fabsf(dec.sy - 142.0f) < 0.01f);
    CHECK(dec.has_win_pt && fabsf(dec.wx - 40.0f) < 0.01f && fabsf(dec.wy - 60.0f) < 0.01f);

    // Unregistering popup 1001 restores active_wid fallback to 1000 and clears origin/popup entries.
    darwin_windowserver_unregister_window(&window_server, 1001);
    kernel_darwin_windowserver_notify_destroy(1001);
    CHECK_EQ(kernel_darwin_windowserver_get_popup(1001, NULL, NULL, NULL), 0);
    CHECK_EQ(kernel_darwin_windowserver_get_window_origin(1001, NULL, NULL), 0);
    kernel_darwin_windowserver_notify_destroy(1000);
}

static void test_virtual_mouse_multiclick_deltas_and_trackpad_gestures(void) {
    unsigned char raw[248];
    DecodedSlsEvent dec = {0};

    // 1. Auto multi-click detection: 3 rapid clicks within 500ms and <= 4px -> click_state 1, 2, 3.
    DarwinVirtualEvent md = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 120.0, .y = 80.0, .button = 0};
    DarwinVirtualEvent mu = {.kind = DARWIN_VEV_MOUSE_UP, .x = 120.0, .y = 80.0, .button = 0};
    uint64_t t = UINT64_C(10000000000);
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &md, 1000, 0x564d, t, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 1);
    n = darwin_windowserver_encode_sls_event(&window_server, &mu, 1000, 0x564d, t + 40000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 1);

    n = darwin_windowserver_encode_sls_event(&window_server, &md, 1000, 0x564d, t + 150000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 2);
    n = darwin_windowserver_encode_sls_event(&window_server, &mu, 1000, 0x564d, t + 190000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 2);

    n = darwin_windowserver_encode_sls_event(&window_server, &md, 1000, 0x564d, t + 320000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 3);

    // >500ms gap resets click_state back to 1.
    n = darwin_windowserver_encode_sls_event(&window_server, &md, 1000, 0x564d, t + 1200000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 1);

    // 2. Relative pointer motion deltas (0x04 / 0x05) on drag.
    DarwinVirtualEvent drag = {.kind = DARWIN_VEV_MOUSE_DRAG, .x = 135.0, .y = 92.0, .button = 0};
    n = darwin_windowserver_encode_sls_event(&window_server, &drag, 1000, 0x564d, t + 1220000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 6);
    CHECK_EQ(dec.delta_x, 15);
    CHECK_EQ(dec.delta_y, 12);

    // 3. Trackpad scroll with Began/Changed/Momentum phases.
    DarwinVirtualEvent scr = {
        .kind = DARWIN_VEV_SCROLL, .x = 135.0, .y = 92.0,
        .scroll_x = -6.0, .scroll_y = 24.0,
        .scroll_phase = 4u, .momentum_phase = 1u,
    };
    n = darwin_windowserver_encode_sls_event(&window_server, &scr, 1000, 0x564d, t + 1300000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 22);
    CHECK_EQ(dec.scroll_phase, 4u);
    CHECK_EQ(dec.momentum_phase, 1u);

    // 4. Trackpad gestures: Magnify (30), Rotate (18), SmartMagnify (32).
    DarwinVirtualEvent mag = {.kind = DARWIN_VEV_MAGNIFY, .x = 100.0, .y = 100.0, .dx = 0.25, .scroll_phase = 4u};
    n = darwin_windowserver_encode_sls_event(&window_server, &mag, 1000, 0x564d, t + 1400000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 30);
    CHECK_EQ(dec.gesture_phase, 4u);
    CHECK(fabsf(dec.gesture_val - 0.25f) < 0.001f);

    DarwinVirtualEvent rot = {.kind = DARWIN_VEV_ROTATE, .x = 100.0, .y = 100.0, .dx = -15.0, .scroll_phase = 4u};
    n = darwin_windowserver_encode_sls_event(&window_server, &rot, 1000, 0x564d, t + 1450000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 18);
    CHECK(fabsf(dec.gesture_val - (-15.0f)) < 0.01f);

    DarwinVirtualEvent sm = {.kind = DARWIN_VEV_SMART_MAGNIFY, .x = 100.0, .y = 100.0};
    n = darwin_windowserver_encode_sls_event(&window_server, &sm, 1000, 0x564d, t + 1500000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 32);
}

static void test_cross_window_multiclick_reset_and_slot_churn(void) {
    unsigned char raw[248];
    DecodedSlsEvent dec = {0};
    uint64_t t = UINT64_C(20000000000);

    // Click in window 1000 then within 100ms click at same coords in window 1001 -> must reset to click_state=1.
    DarwinVirtualEvent md = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 60.0, .y = 60.0, .button = 0};
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &md, 1000, 0x564d, t, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 1);
    n = darwin_windowserver_encode_sls_event(&window_server, &md, 1001, 0x564d, t + 100000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 1);

    // Same window, different button (left -> right) within 100ms -> must reset to click_state=1.
    DarwinVirtualEvent rmd = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 60.0, .y = 60.0, .button = 1};
    n = darwin_windowserver_encode_sls_event(&window_server, &rmd, 1001, 0x564d, t + 150000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 1 && dec.sls_type == 3);

    // Same window, >4px movement within 100ms -> must reset to click_state=1.
    DarwinVirtualEvent far_md = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 80.0, .y = 60.0, .button = 1};
    n = darwin_windowserver_encode_sls_event(&window_server, &far_md, 1001, 0x564d, t + 200000000ULL, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec) && dec.click_state == 1);

    // Churn 40 transient popup windows (>32 capacity) and verify register/unregister never exhausts slots.
    for (uint32_t wid = 1100; wid < 1140; ++wid) {
        kernel_darwin_windowserver_set_window_origin(wid, (int32_t)(wid - 1100) * 5, 50);
        kernel_darwin_windowserver_set_popup(wid, 1000, 100, 48);
        uint32_t p = 0;
        int32_t px = 0, py = 0;
        CHECK_EQ(kernel_darwin_windowserver_get_popup(wid, &p, &px, &py), 1);
        CHECK_EQ(p, 1000);
        darwin_windowserver_unregister_window(&window_server, wid);
        kernel_darwin_windowserver_notify_destroy(wid);
        CHECK_EQ(kernel_darwin_windowserver_get_popup(wid, &p, &px, &py), 0);
    }
}

static void test_high_frequency_mixed_input_flood_preserves_clicks(void) {
    kernel_darwin_windowserver_clear_events();
    // Flood 40 interleaved moves, scrolls, and pinches around 2 real clicks; clicks must never be dropped.
    for (int i = 0; i < 20; ++i) {
        DarwinVirtualEvent mv = {.kind = DARWIN_VEV_MOUSE_MOVE, .win_id = 0x400003e8u, .x = (double)i, .y = 50.0};
        DarwinVirtualEvent sc = {.kind = DARWIN_VEV_SCROLL, .win_id = 0x400003e8u, .scroll_y = 4.0, .scroll_phase = 4u};
        kernel_darwin_windowserver_push_event(&mv);
        kernel_darwin_windowserver_push_event(&sc);
    }
    DarwinVirtualEvent d1 = {.kind = DARWIN_VEV_MOUSE_DOWN, .win_id = 0x400003e8u, .x = 40.0, .y = 200.0, .button = 0};
    DarwinVirtualEvent u1 = {.kind = DARWIN_VEV_MOUSE_UP, .win_id = 0x400003e8u, .x = 40.0, .y = 200.0, .button = 0};
    DarwinVirtualEvent mag = {.kind = DARWIN_VEV_MAGNIFY, .win_id = 0x400003e8u, .dx = 0.2, .scroll_phase = 4u};
    kernel_darwin_windowserver_push_event(&d1);
    kernel_darwin_windowserver_push_event(&mag);
    kernel_darwin_windowserver_push_event(&u1);

    int downs = 0, ups = 0, mags = 0;
    DarwinVirtualEvent ev;
    while (kernel_darwin_windowserver_pop_event(&ev)) {
        if (ev.kind == DARWIN_VEV_MOUSE_DOWN) ++downs;
        else if (ev.kind == DARWIN_VEV_MOUSE_UP) ++ups;
        else if (ev.kind == DARWIN_VEV_MAGNIFY) ++mags;
    }
    CHECK_EQ(downs, 1);
    CHECK_EQ(ups, 1);
    CHECK_EQ(mags, 1);
}

static void test_all_modifier_combinations_and_special_keys(void) {
    unsigned char raw[248];
    DecodedSlsEvent dec = {0};
    // Shift (1<<0) + CapsLock (1<<1) + Ctrl (1<<2) + Opt (1<<3) + Cmd (1<<6)
    uint32_t all_mods = (1u << 0) | (1u << 1) | (1u << 2) | (1u << 3) | (1u << 6);
    DarwinVirtualEvent kev = {.kind = DARWIN_VEV_KEY_DOWN, .keycode = 0x35u /* Escape */, .modifiers = all_mods};
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &kev, 1000, 0x564d, 500, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 10);
    CHECK_EQ(dec.keycode, 0x35u);
    CHECK((dec.flags & 0x1f0000u) == 0x1f0000u);

    // Backspace (0x33), Return (0x24), Tab (0x30)
    const uint32_t special_kcs[3] = {0x33u, 0x24u, 0x30u};
    for (int i = 0; i < 3; ++i) {
        DarwinVirtualEvent sk = {.kind = DARWIN_VEV_KEY_DOWN, .keycode = special_kcs[i]};
        n = darwin_windowserver_encode_sls_event(&window_server, &sk, 1000, 0x564d, (uint64_t)(600 + i), raw);
        CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
        CHECK_EQ(dec.keycode, special_kcs[i]);
    }
}

static void test_multi_window_focus_switching_and_independent_clicks(void) {
    unsigned char raw[248];
    DecodedSlsEvent f1 = {0}, d1 = {0}, u1 = {0}, f2 = {0}, d2 = {0}, u2 = {0};

    // 3 simultaneous top-level windows (like Stickies): focus + click on wid 2001 then wid 2002.
    DarwinVirtualEvent ev_f1 = {.kind = DARWIN_VEV_FOCUS, .win_id = 0x400007d1u, .focused = 1};
    DarwinVirtualEvent ev_d1 = {.kind = DARWIN_VEV_MOUSE_DOWN, .win_id = 0x400007d1u, .x = 80.0, .y = 90.0, .button = 0};
    DarwinVirtualEvent ev_u1 = {.kind = DARWIN_VEV_MOUSE_UP, .win_id = 0x400007d1u, .x = 80.0, .y = 90.0, .button = 0};
    DarwinVirtualEvent ev_f2 = {.kind = DARWIN_VEV_FOCUS, .win_id = 0x400007d2u, .focused = 1};
    DarwinVirtualEvent ev_d2 = {.kind = DARWIN_VEV_MOUSE_DOWN, .win_id = 0x400007d2u, .x = 120.0, .y = 140.0, .button = 0};
    DarwinVirtualEvent ev_u2 = {.kind = DARWIN_VEV_MOUSE_UP, .win_id = 0x400007d2u, .x = 120.0, .y = 140.0, .button = 0};

    size_t n = darwin_windowserver_encode_sls_event(&window_server, &ev_f1, 2001, 0x564d, 1000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &f1));
    CHECK_EQ(f1.wid, 2001u);

    n = darwin_windowserver_encode_sls_event(&window_server, &ev_d1, 2001, 0x564d, 1010, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &d1));
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_u1, 2001, 0x564d, 1020, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &u1));
    CHECK_EQ(d1.wid, 2001u);
    CHECK_EQ(u1.wid, 2001u);
    CHECK_EQ(d1.ev_num, u1.ev_num);

    n = darwin_windowserver_encode_sls_event(&window_server, &ev_f2, 2002, 0x564d, 1030, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &f2));
    CHECK_EQ(f2.wid, 2002u);

    n = darwin_windowserver_encode_sls_event(&window_server, &ev_d2, 2002, 0x564d, 1040, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &d2));
    n = darwin_windowserver_encode_sls_event(&window_server, &ev_u2, 2002, 0x564d, 1050, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &u2));
    CHECK_EQ(d2.wid, 2002u);
    CHECK_EQ(u2.wid, 2002u);
    CHECK_EQ(d2.ev_num, u2.ev_num);
    CHECK(d2.ev_num != d1.ev_num);
    CHECK_EQ(d2.click_state, 1); // cross-window click resets click_state to 1
}

static void test_slider_drag_smooth_coalescing_and_deltas(void) {
    unsigned char raw[248];
    DecodedSlsEvent dec = {0};
    // Horizontal slider drag (e.g. Digital Color Meter Aperture Size): dx positive, dy zero.
    DarwinVirtualEvent dr = {
        .kind = DARWIN_VEV_MOUSE_DRAG,
        .win_id = 0x400003e8u,
        .x = 72.0,
        .y = 182.0,
        .dx = 12.5,
        .dy = 0.0,
        .button = 0,
    };
    size_t n = darwin_windowserver_encode_sls_event(&window_server, &dr, 1000, 0x564d, 2000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
    CHECK_EQ(dec.sls_type, 6); // kCGEventLeftMouseDragged
    CHECK_EQ(dec.delta_x, 12);
    CHECK_EQ(dec.delta_y, 0);
}

static void test_trackpad_momentum_scroll_and_cancel_phase(void) {
    unsigned char raw[248];
    DecodedSlsEvent dec = {0};
    const uint32_t phases[4] = {1u /* Began */, 4u /* Changed */, 8u /* Ended */, 16u /* Cancelled */};
    for (int i = 0; i < 4; ++i) {
        DarwinVirtualEvent sc = {
            .kind = DARWIN_VEV_SCROLL,
            .win_id = 0x400003e8u,
            .x = 200.0,
            .y = 200.0,
            .scroll_x = 0.0,
            .scroll_y = (i == 2 || i == 3) ? 0.0 : -15.0,
            .scroll_phase = phases[i],
            .momentum_phase = (i == 2) ? 1u : 0u,
        };
        size_t n = darwin_windowserver_encode_sls_event(&window_server, &sc, 1000, 0x564d, (uint64_t)(3000 + i), raw);
        CHECK(n > 0 && decode_sls_tlv(raw, n, &dec));
        CHECK_EQ(dec.sls_type, 22);
        CHECK_EQ(dec.scroll_phase, phases[i]);
        CHECK_EQ(dec.momentum_phase, (i == 2) ? 1u : 0u);
    }
}

static void test_minimize_and_destroy_multi_window_isolation(void) {
    kernel_darwin_windowserver_set_window_origin(3001, 100, 100);
    kernel_darwin_windowserver_set_window_origin(3002, 200, 200);
    kernel_darwin_windowserver_set_window_origin(3003, 300, 300);
    kernel_darwin_windowserver_set_window_logical_size(3003, 472, 351);
    kernel_darwin_windowserver_set_popup(3004, 3003, 50, 40);

    // Destroy 3002 and unregister 3001; 3003 + its popup 3004 must remain intact.
    kernel_darwin_windowserver_notify_destroy(3002);
    darwin_windowserver_unregister_window(&window_server, 3001);

    uint32_t parent = 0;
    int32_t px = 0, py = 0;
    CHECK_EQ(kernel_darwin_windowserver_get_popup(3004, &parent, &px, &py), 1);
    CHECK_EQ(parent, 3003u);
    CHECK_EQ(px, 50);
    CHECK_EQ(py, 40);

    darwin_windowserver_unregister_window(&window_server, 3004);
    darwin_windowserver_unregister_window(&window_server, 3003);
}

int main(void) {
    darwin_windowserver_init(&window_server);
    test_click_event_number_pairing();
    test_motion_coalescing_preserves_clicks();
    test_focus_event_encoding();
    test_script_events_state_machine();
    test_retina_scale_default();
    test_multi_window_scale_and_resize_state_machine();
    test_drag_coalescing_and_button_types();
    test_modifier_shortcuts_and_window_close();
    test_explicit_wid_isolation_and_popup_lifecycle();
    test_surface_layout_vmia_window_keys();
    test_surface_layout_planar_hevc_x420();
    test_text_input_and_keypad_encoding();
    test_window_resize_sentinel_encoding();
    test_popup_click_screen_origin_and_unregister();
    test_virtual_mouse_multiclick_deltas_and_trackpad_gestures();
    test_cross_window_multiclick_reset_and_slot_churn();
    test_high_frequency_mixed_input_flood_preserves_clicks();
    test_all_modifier_combinations_and_special_keys();
    test_multi_window_focus_switching_and_independent_clicks();
    test_slider_drag_smooth_coalescing_and_deltas();
    test_trackpad_momentum_scroll_and_cancel_phase();
    test_minimize_and_destroy_multi_window_isolation();
    return check_result();
}
