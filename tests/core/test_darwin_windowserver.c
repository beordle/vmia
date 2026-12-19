// Headless virtual WindowServer input/focus/queue state-machine tests.
// Exercises eventNumber pairing, 120Hz pointer coalescing without dropping clicks,
// focus event TLV encoding, and scripted input transitions.

#include "check.h"
#include "core/task/darwin_windowserver.h"

#include <math.h>
#include <stdint.h>
#include <string.h>

typedef struct {
    uint32_t sls_type;
    uint32_t wid;
    uint32_t cid;
    uint32_t ev_num;
    uint32_t click_state;
    uint32_t button;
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
            else if (field == 0x00) { out->ev_num = v; out->has_ev_num = 1; }
            else if (field == 0x01) out->click_state = v;
            else if (field == 0x03) out->button = v;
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

static void test_click_event_number_pairing(void) {
    unsigned char raw[248];
    DecodedSlsEvent d1, g1, u1, d2, u2;

    DarwinVirtualEvent ev_down = {.kind = DARWIN_VEV_MOUSE_DOWN, .x = 42.0, .y = 215.0, .button = 0};
    DarwinVirtualEvent ev_drag = {.kind = DARWIN_VEV_MOUSE_DRAG, .x = 44.0, .y = 216.0, .button = 0};
    DarwinVirtualEvent ev_up = {.kind = DARWIN_VEV_MOUSE_UP, .x = 44.0, .y = 216.0, .button = 0};

    size_t n = darwin_windowserver_encode_sls_event(&ev_down, 1000, 0x564d, 1000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &d1));
    CHECK_EQ(d1.sls_type, 1);
    CHECK_EQ(d1.wid, 1000);
    CHECK_EQ(d1.has_ev_num, 1);
    CHECK_EQ(d1.click_state, 1);
    CHECK(fabsf(d1.wx - 42.0f) < 0.01f && fabsf(d1.wy - 215.0f) < 0.01f);

    n = darwin_windowserver_encode_sls_event(&ev_drag, 1000, 0x564d, 2000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &g1));
    CHECK_EQ(g1.sls_type, 6);
    CHECK_EQ(g1.ev_num, d1.ev_num);

    n = darwin_windowserver_encode_sls_event(&ev_up, 1000, 0x564d, 3000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &u1));
    CHECK_EQ(u1.sls_type, 2);
    // Regression: mouseDown / mouseDrag / mouseUp must share the exact same eventNumber.
    CHECK_EQ(u1.ev_num, d1.ev_num);

    // Next click must advance eventNumber by +1 and again match its mouseUp.
    n = darwin_windowserver_encode_sls_event(&ev_down, 1000, 0x564d, 4000, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &d2));
    CHECK_EQ(d2.ev_num, d1.ev_num + 1u);

    n = darwin_windowserver_encode_sls_event(&ev_up, 1000, 0x564d, 5000, raw);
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
    DecodedSlsEvent f_on, f_off;

    DarwinVirtualEvent gain = {.kind = DARWIN_VEV_FOCUS, .focused = 1};
    size_t n = darwin_windowserver_encode_sls_event(&gain, 1000, 0x564d, 100, raw);
    CHECK(n > 0 && decode_sls_tlv(raw, n, &f_on));
    CHECK_EQ(f_on.sls_type, 15);
    CHECK(f_on.has_screen_pt && f_on.has_win_pt);
    CHECK(fabsf(f_on.sx - (-1000.0f)) < 0.01f && fabsf(f_on.sy - 1.0f) < 0.01f);
    CHECK(fabsf(f_on.wx - (-1000.0f)) < 0.01f && fabsf(f_on.wy - 1.0f) < 0.01f);

    DarwinVirtualEvent loss = {.kind = DARWIN_VEV_FOCUS, .focused = 0};
    n = darwin_windowserver_encode_sls_event(&loss, 1000, 0x564d, 200, raw);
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

int main(void) {
    test_click_event_number_pairing();
    test_motion_coalescing_preserves_clicks();
    test_focus_event_encoding();
    test_script_events_state_machine();
    test_retina_scale_default();
    return check_result();
}
