// Built-in host-independent virtual WindowServer (com.apple.windowserver.active)
// and CARenderServer (com.apple.CARenderServer) in pure core/.
// Used automatically when no macOS host graphics bridge is active (Linux, Win32,
// Wasm, and macOS --debug darwin-portable).

#include "personality/darwin/windowserver.h"
#include "abi/darwin/wire.h"
#include "core/host_memory.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "personality/darwin/internal.h"
#include "personality/darwin/surface.h"
#include "core/task/clock.h"
#include "core/task/task.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum {
    WS_MIG_CONNECT = 0x7152,           // 29010 -> 29110
    WS_MIG_SESSION = 0x7148,           // 29000 -> 29100
    WS_MIG_GET_PORT_A = 0x714c,        // 29004 -> 29104
    WS_MIG_GET_PORT_B = 0x7728,        // 30504 -> 30604
    WS_MIG_NEW_CONNECTION = 0x7d00,    // 32000 -> 32100
    WS_MIG_NEW_WINDOW = 0x7637,        // 30263 -> 30363
    WS_MIG_ADD_SURFACE = 0x758a,       // 30090 -> 30190 (CGSAddSurface / SLSAddSurface)
    WS_MIG_GET_SURFACE_BOUNDS = 0x7595, // 30101 -> 30201 (CGSGetSurfaceBounds / SLSGetSurfaceBounds)
    WS_MIG_GET_SURFACE_COLOR_PROFILE = 0x762f, // 30255 -> 30355 (SLSCopySurfaceColorSpace)
    WS_MIG_ADD_COLOR_SPACE = 0x7d35,   // 32053 -> 32153 (CGSColorSpaceRegistryAddColorSpace)
    WS_MIG_COPY_COLOR_SPACE = 0x7d36,  // 32054 -> 32154 (CGSColorSpaceRegistryCopyColorSpace)
    WS_MIG_DISPLAY_SHMEM = 0x7d06,     // 32006 -> 32106
    WS_MIG_GLOBAL_SHMEM = 0x84d6,      // 34006 -> 34106
    WS_MIG_DISPLAY_LIST = 0x84d3,      // 34003 -> 34103
    CA_MIG_REGISTER_CLIENT = 0x9d0a,   // 40202 -> 40302
    CA_MIG_CREATE_CONTEXT = 0x9d10,    // 40208 -> 40308
    CA_MIG_GET_CLIENT_INFO = 0x9d11,   // 40209 -> 40309
    CA_MIG_GET_DISPLAYS = 0x9d27,      // 40231 -> 40331
    CA_MIG_QUERY_LIMITS_A = 0x9d3d,    // 40253 -> 40353
    CA_MIG_QUERY_LIMITS_B = 0x9d50,    // 40272 -> 40372
    WS_VIRTUAL_DISPLAY_GEN = 1,
    WS_VIRTUAL_CID = 0x258,
    MACH_PORT_SEND_DISP = 17,          // MACH_MSG_TYPE_PORT_SEND
};

typedef DarwinWindowServerWindow WsWindow;

// What a program's window server starts with, made on first use: kernel_darwin_reset and
// kernel_darwin_fork leave the process's state zeroed.
static DarwinWindowServer *ws_state(DarwinAbiState *state) {
    DarwinWindowServer *ws = &state->windowserver;
    if (!ws->next_wid) darwin_windowserver_init(ws);
    return ws;
}

void darwin_windowserver_init(DarwinWindowServer *ws) {
    memset(ws, 0, sizeof(*ws));
    ws->next_wid = 1000;
    ws->active_wid = 1000;
    ws->next_surface_id = 1;
    ws->last_cs_id = 0xdf7d28d9u; // CGColorSpaceGetIdentifier(kCGColorSpaceSRGB)
    ws->next_ca_client_id = 0x20ec1d97u;
    ws->next_ca_context_id = 0x1001;
    ws->mouse_event_number = 1;
    ws->click_state = 1;
}

void darwin_windowserver_release(DarwinWindowServer *ws) {
    for (size_t i = 0; i < DARWIN_WS_COLOR_SPACES; ++i) free(ws->color_spaces[i].bytes);
    memset(ws, 0, sizeof(*ws));
}

static WsWindow *ws_find_window(DarwinWindowServer *ws, uint32_t wid) {
    for (size_t i = 0; i < DARWIN_WS_WINDOWS; ++i)
        if (ws->windows[i].active && ws->windows[i].wid == wid) return &ws->windows[i];
    return NULL;
}

static WsWindow *ws_find_window_by_ca(DarwinWindowServer *ws, uint32_t ca_client_id) {
    if (!ca_client_id) return NULL;
    for (size_t i = 0; i < DARWIN_WS_WINDOWS; ++i)
        if (ws->windows[i].active && ws->windows[i].ca_client_id == ca_client_id) return &ws->windows[i];
    return NULL;
}

static WsWindow *ws_register_window(DarwinWindowServer *ws, uint32_t wid) {
    WsWindow *w = ws_find_window(ws, wid);
    if (w) return w;
    for (size_t i = 0; i < DARWIN_WS_WINDOWS; ++i) {
        if (!ws->windows[i].active) {
            memset(&ws->windows[i], 0, sizeof(ws->windows[i]));
            ws->windows[i].active = 1;
            ws->windows[i].wid = wid;
            return &ws->windows[i];
        }
    }
    // Table full: evict the oldest non-primary slot (lowest wid > 1000 that isn't active)
    // so long-running sessions opening 32+ transient menus/tooltips never drop input.
    size_t victim = DARWIN_WS_WINDOWS;
    uint32_t min_wid = UINT32_MAX;
    for (size_t i = 0; i < DARWIN_WS_WINDOWS; ++i) {
        if (ws->windows[i].wid == 1000 || ws->windows[i].wid == ws->active_wid) continue;
        if (ws->windows[i].wid < min_wid) {
            min_wid = ws->windows[i].wid;
            victim = i;
        }
    }
    if (victim < DARWIN_WS_WINDOWS) {
        memset(&ws->windows[victim], 0, sizeof(ws->windows[victim]));
        ws->windows[victim].active = 1;
        ws->windows[victim].wid = wid;
        return &ws->windows[victim];
    }
    return NULL;
}

void darwin_windowserver_unregister_window(DarwinWindowServer *ws, uint32_t wid) {
    if (!wid) return;
    for (size_t i = 0; i < DARWIN_WS_WINDOWS; ++i) {
        if (ws->windows[i].active && ws->windows[i].wid == wid) {
            memset(&ws->windows[i], 0, sizeof(ws->windows[i]));
            break;
        }
    }
    if (ws->active_wid == wid) {
        uint32_t fallback = 1000;
        for (size_t i = 0; i < DARWIN_WS_WINDOWS; ++i) {
            if (ws->windows[i].active) {
                fallback = ws->windows[i].wid;
                break;
            }
        }
        ws->active_wid = fallback;
        kernel_darwin_windowserver_set_active_wid(fallback);
    }
}

static void ca_record_client(DarwinWindowServer *ws, uint32_t port, uint32_t client_id) {
    for (size_t i = 0; i < DARWIN_WS_CA_CLIENTS; ++i) {
        if (ws->ca_clients[i].port == 0 || ws->ca_clients[i].port == port) {
            ws->ca_clients[i].port = port;
            ws->ca_clients[i].client_id = client_id;
            return;
        }
    }
    ws->ca_clients[0].port = port;
    ws->ca_clients[0].client_id = client_id;
}

static uint32_t ca_lookup_client(DarwinWindowServer *ws, uint32_t port) {
    for (size_t i = 0; i < DARWIN_WS_CA_CLIENTS; ++i)
        if (ws->ca_clients[i].port == port) return ws->ca_clients[i].client_id;
    return 0;
}

// Decode a single-string bplist00 (as sent by CGSPropertyListCreateSerializedBytes
// for kCGSWindowTitle) into UTF-8. Supports both ASCII (0x5x) and UTF-16BE (0x6x).
static int ws_decode_bplist_string(const unsigned char *buf, size_t len, char *out, size_t cap) {
    if (!buf || !out || cap == 0 || len < 10) return 0;
    if (memcmp(buf, "bplist00", 8) != 0) return 0;
    uint8_t marker = buf[8];
    uint8_t kind = marker & 0xf0u;
    if (kind != 0x50u && kind != 0x60u) return 0;
    size_t count = marker & 0x0fu;
    size_t pos = 9;
    if (count == 0x0fu) {
        if (pos >= len) return 0;
        uint8_t int_marker = buf[pos++];
        if ((int_marker & 0xf0u) != 0x10u) return 0;
        size_t nbytes = (size_t)1u << (int_marker & 0x0fu);
        if (nbytes > 4 || pos + nbytes > len) return 0;
        count = 0;
        for (size_t i = 0; i < nbytes; ++i) count = (count << 8) | buf[pos++];
    }
    if (kind == 0x50u) {
        if (pos + count > len) return 0;
        size_t n = count < cap - 1 ? count : cap - 1;
        memcpy(out, buf + pos, n);
        out[n] = '\0';
        return 1;
    }
    // UTF-16BE -> UTF-8
    if (count > (len - pos) / 2u) return 0;
    size_t w = 0;
    for (size_t i = 0; i < count; ++i) {
        uint16_t u = (uint16_t)(((uint16_t)buf[pos + i * 2] << 8) | buf[pos + i * 2 + 1]);
        if (u < 0x80u) {
            if (w + 1 >= cap) break;
            out[w++] = (char)u;
        } else if (u < 0x800u) {
            if (w + 2 >= cap) break;
            out[w++] = (char)(0xc0u | (u >> 6));
            out[w++] = (char)(0x80u | (u & 0x3fu));
        } else {
            if (w + 3 >= cap) break;
            out[w++] = (char)(0xe0u | (u >> 12));
            out[w++] = (char)(0x80u | ((u >> 6) & 0x3fu));
            out[w++] = (char)(0x80u | (u & 0x3fu));
        }
    }
    out[w] = '\0';
    return 1;
}

static uint16_t ws_macos_key_to_char(uint32_t keycode, uint32_t mods) {
    int shift = (mods & 1u) != 0;
    switch (keycode) {
    case 0x00: return shift ? 'A' : 'a';
    case 0x0b: return shift ? 'B' : 'b';
    case 0x08: return shift ? 'C' : 'c';
    case 0x02: return shift ? 'D' : 'd';
    case 0x0e: return shift ? 'E' : 'e';
    case 0x03: return shift ? 'F' : 'f';
    case 0x05: return shift ? 'G' : 'g';
    case 0x04: return shift ? 'H' : 'h';
    case 0x22: return shift ? 'I' : 'i';
    case 0x26: return shift ? 'J' : 'j';
    case 0x28: return shift ? 'K' : 'k';
    case 0x25: return shift ? 'L' : 'l';
    case 0x2e: return shift ? 'M' : 'm';
    case 0x2d: return shift ? 'N' : 'n';
    case 0x1f: return shift ? 'O' : 'o';
    case 0x23: return shift ? 'P' : 'p';
    case 0x0c: return shift ? 'Q' : 'q';
    case 0x0f: return shift ? 'R' : 'r';
    case 0x01: return shift ? 'S' : 's';
    case 0x11: return shift ? 'T' : 't';
    case 0x20: return shift ? 'U' : 'u';
    case 0x09: return shift ? 'V' : 'v';
    case 0x0d: return shift ? 'W' : 'w';
    case 0x07: return shift ? 'X' : 'x';
    case 0x10: return shift ? 'Y' : 'y';
    case 0x06: return shift ? 'Z' : 'z';
    case 0x12: return shift ? '!' : '1';
    case 0x13: return shift ? '@' : '2';
    case 0x14: return shift ? '#' : '3';
    case 0x15: return shift ? '$' : '4';
    case 0x17: return shift ? '%' : '5';
    case 0x16: return shift ? '^' : '6';
    case 0x1a: return shift ? '&' : '7';
    case 0x1c: return shift ? '*' : '8';
    case 0x19: return shift ? '(' : '9';
    case 0x1d: return shift ? ')' : '0';
    case 0x1b: return shift ? '_' : '-';
    case 0x18: return shift ? '+' : '=';
    case 0x21: return shift ? '{' : '[';
    case 0x1e: return shift ? '}' : ']';
    case 0x2a: return shift ? '|' : '\\';
    case 0x29: return shift ? ':' : ';';
    case 0x27: return shift ? '"' : '\'';
    case 0x2b: return shift ? '<' : ',';
    case 0x2f: return shift ? '>' : '.';
    case 0x2c: return shift ? '?' : '/';
    case 0x32: return shift ? '~' : '`';
    case 0x41: return '.';  // Keypad Decimal
    case 0x43: return '*';  // Keypad Multiply
    case 0x45: return '+';  // Keypad Plus
    case 0x4b: return '/';  // Keypad Divide
    case 0x4c: return '\r'; // Keypad Enter
    case 0x4e: return '-';  // Keypad Minus
    case 0x51: return '=';  // Keypad Equals
    case 0x52: return '0';  // Keypad 0..9
    case 0x53: return '1';
    case 0x54: return '2';
    case 0x55: return '3';
    case 0x56: return '4';
    case 0x57: return '5';
    case 0x58: return '6';
    case 0x59: return '7';
    case 0x5b: return '8';
    case 0x5c: return '9';
    case 0x24: return '\r'; // Return
    case 0x30: return '\t'; // Tab
    case 0x31: return ' ';  // Space
    case 0x33: return 0x7f; // Backspace/Delete
    case 0x35: return 0x1b; // Escape
    default: return 0;
    }
}

static uint32_t ws_char_to_macos_keycode(uint32_t ch) {
    switch (ch) {
    case 'a': case 'A': return 0x00;
    case 's': case 'S': return 0x01;
    case 'd': case 'D': return 0x02;
    case 'f': case 'F': return 0x03;
    case 'h': case 'H': return 0x04;
    case 'g': case 'G': return 0x05;
    case 'z': case 'Z': return 0x06;
    case 'x': case 'X': return 0x07;
    case 'c': case 'C': return 0x08;
    case 'v': case 'V': return 0x09;
    case 'b': case 'B': return 0x0b;
    case 'q': case 'Q': return 0x0c;
    case 'w': case 'W': return 0x0d;
    case 'e': case 'E': return 0x0e;
    case 'r': case 'R': return 0x0f;
    case 'y': case 'Y': return 0x10;
    case 't': case 'T': return 0x11;
    case '1': case '!': return 0x12;
    case '2': case '@': return 0x13;
    case '3': case '#': return 0x14;
    case '4': case '$': return 0x15;
    case '6': case '^': return 0x16;
    case '5': case '%': return 0x17;
    case '=': case '+': return 0x18;
    case '9': case '(': return 0x19;
    case '7': case '&': return 0x1a;
    case '-': case '_': return 0x1b;
    case '8': case '*': return 0x1c;
    case '0': case ')': return 0x1d;
    case ']': case '}': return 0x1e;
    case 'o': case 'O': return 0x1f;
    case 'u': case 'U': return 0x20;
    case '[': case '{': return 0x21;
    case 'i': case 'I': return 0x22;
    case 'p': case 'P': return 0x23;
    case '\r': case '\n': return 0x24;
    case 'l': case 'L': return 0x25;
    case 'j': case 'J': return 0x26;
    case '\'': case '"': return 0x27;
    case 'k': case 'K': return 0x28;
    case ';': case ':': return 0x29;
    case '\\': case '|': return 0x2a;
    case ',': case '<': return 0x2b;
    case '/': case '?': return 0x2c;
    case 'n': case 'N': return 0x2d;
    case 'm': case 'M': return 0x2e;
    case '.': case '>': return 0x2f;
    case '\t': return 0x30;
    case ' ': return 0x31;
    case '`': case '~': return 0x32;
    default: return 0xff;
    }
}

static void put_be32(unsigned char *p, uint32_t v) {
    p[0] = (unsigned char)(v >> 24);
    p[1] = (unsigned char)(v >> 16);
    p[2] = (unsigned char)(v >> 8);
    p[3] = (unsigned char)(v);
}

static void put_be64(unsigned char *p, uint64_t v) {
    put_be32(p, (uint32_t)(v >> 32));
    put_be32(p + 4, (uint32_t)v);
}

static size_t tlv_i32(unsigned char *out, size_t off, uint8_t field, uint32_t val) {
    out[off + 0] = 0x00;
    out[off + 1] = 0x01;
    out[off + 2] = 0x40; // 32-bit int
    out[off + 3] = field;
    put_be32(out + off + 4, val);
    return off + 8;
}

static size_t tlv_i64(unsigned char *out, size_t off, uint8_t field, uint64_t val) {
    out[off + 0] = 0x00;
    out[off + 1] = 0x01;
    out[off + 2] = 0x00; // 64-bit int
    out[off + 3] = field;
    put_be64(out + off + 4, val);
    return off + 12;
}

static size_t tlv_pt(unsigned char *out, size_t off, uint8_t field, float x, float y) {
    uint32_t bx = 0, by = 0;
    memcpy(&bx, &x, 4);
    memcpy(&by, &y, 4);
    out[off + 0] = 0x00;
    out[off + 1] = 0x02;
    out[off + 2] = 0xc0; // 2x 32-bit float
    out[off + 3] = field;
    put_be32(out + off + 4, bx);
    put_be32(out + off + 8, by);
    return off + 12;
}

size_t darwin_windowserver_encode_sls_event(DarwinWindowServer *ws, const DarwinVirtualEvent *ev, uint32_t wid, uint32_t cid,
                                            uint64_t time_ns, unsigned char out[248]) {
    if (!ev || !out) return 0;
    uint32_t sls_type = 0;
    switch (ev->kind) {
    case DARWIN_VEV_MOUSE_MOVE: sls_type = 5; break; // kCGEventMouseMoved
    case DARWIN_VEV_MOUSE_DOWN:
        sls_type = ev->button == 1 ? 3u : (ev->button == 2 ? 25u : 1u);
        break;
    case DARWIN_VEV_MOUSE_UP:
        sls_type = ev->button == 1 ? 4u : (ev->button == 2 ? 26u : 2u);
        break;
    case DARWIN_VEV_MOUSE_DRAG:
        sls_type = ev->button == 1 ? 7u : (ev->button == 2 ? 27u : 6u);
        break;
    case DARWIN_VEV_SCROLL: sls_type = 22; break; // kCGEventScrollWheel
    case DARWIN_VEV_KEY_DOWN: sls_type = 10; break; // kCGEventKeyDown
    case DARWIN_VEV_KEY_UP: sls_type = 11; break;   // kCGEventKeyUp
    case DARWIN_VEV_WINDOW_CLOSE: sls_type = 10; break; // Cmd+W keyDown
    case DARWIN_VEV_WINDOW_RESIZE: sls_type = 15; break; // NSEventTypeApplicationDefined (resize)
    case DARWIN_VEV_FOCUS: sls_type = 15; break;         // NSEventTypeApplicationDefined (focus)
    case DARWIN_VEV_TEXT_INPUT: sls_type = 10; break;    // kCGEventKeyDown with Unicode char (IME)
    case DARWIN_VEV_MAGNIFY: sls_type = 30; break;       // NSEventTypeMagnify (pinch-to-zoom)
    case DARWIN_VEV_ROTATE: sls_type = 18; break;        // NSEventTypeRotate (two-finger rotate)
    case DARWIN_VEV_SMART_MAGNIFY: sls_type = 32; break; // NSEventTypeSmartMagnify (two-finger double-tap)
    default: return 0;
    }
    uint32_t flags = 0x100u; // non-coalesced
    uint32_t eff_mods = ev->modifiers;
    uint32_t eff_keycode = ev->keycode;
    if (ev->kind == DARWIN_VEV_WINDOW_CLOSE) {
        eff_mods = (1u << 6); // DISPLAY_MOD_META -> Command
        eff_keycode = 0x0du;  // kVK_ANSI_W
    }
    if (eff_mods & (1u << 0)) flags |= 0x020000u; // Shift
    if (eff_mods & (1u << 1)) flags |= 0x010000u; // CapsLock
    if (eff_mods & (1u << 2)) flags |= 0x040000u; // Control
    if (eff_mods & (1u << 3)) flags |= 0x080000u; // Option/Alt
    if (eff_mods & (1u << 6)) flags |= 0x100000u; // Command/Meta

    WsWindow *win = ws_find_window(ws, wid);
    if (ev->kind == DARWIN_VEV_WINDOW_RESIZE && ev->x > 0.0 && ev->y > 0.0) {
        if (win) {
            win->w = ev->x;
            win->h = ev->y;
        }
        kernel_darwin_windowserver_set_window_logical_size(wid, (uint32_t)ev->x, (uint32_t)ev->y);
    }
    // Single source of truth for virtual-screen top-left origin:
    // use the window's exact registered virtual-screen origin (VMIAScreenX/Y),
    // falling back to popup offset for unit tests that only call set_popup().
    double ox = 0.0;
    double oy = 0.0;
    int32_t win_sx = 0, win_sy = 0;
    uint32_t pop_parent = 0;
    int32_t pop_x = 0, pop_y = 0;
    if (kernel_darwin_windowserver_get_window_origin(wid, &win_sx, &win_sy)) {
        ox = (double)win_sx;
        oy = (double)win_sy;
    } else if (kernel_darwin_windowserver_get_popup(wid, &pop_parent, &pop_x, &pop_y) && pop_parent != 0) {
        ox = (double)pop_x;
        oy = (double)pop_y;
    }
    double wx = (ev->kind == DARWIN_VEV_FOCUS) ? -1000.0 : ev->x;
    double wy = (ev->kind == DARWIN_VEV_FOCUS) ? (ev->focused ? 1.0 : 0.0) : ev->y;
    double sx = (ev->kind == DARWIN_VEV_FOCUS)
                    ? wx
                    : ((ev->kind == DARWIN_VEV_WINDOW_RESIZE) ? -2000.0 : (ev->x + ox));
    double sy = (ev->kind == DARWIN_VEV_FOCUS)
                    ? wy
                    : ((ev->kind == DARWIN_VEV_WINDOW_RESIZE) ? (double)(ev->focused ? 1 : 0) : (ev->y + oy));

    // Modern SkyLight event wire format (_SLEventRecordCreateWithBytesModern):
    // 4-byte big-endian version (2) followed by big-endian TLV fields.
    size_t off = 0;
    put_be32(out + off, 2u);
    off += 4;
    off = tlv_i32(out, off, 0x37, sls_type);            // event type
    off = tlv_pt(out, off, 0x38, (float)sx, (float)sy); // screen location (top-left) or resize/focus payload
    off = tlv_pt(out, off, 0x39, (float)wx, (float)wy); // window location or resize/focus payload
    off = tlv_i64(out, off, 0x3a, time_ns);             // timestamp
    off = tlv_i32(out, off, 0x3b, flags);               // CGEventFlags
    off = tlv_i32(out, off, 0x33, wid);                 // window_id
    off = tlv_i32(out, off, 0x34, cid);                 // connection_id

    if (ev->kind == DARWIN_VEV_MOUSE_DOWN || ev->kind == DARWIN_VEV_MOUSE_UP ||
        ev->kind == DARWIN_VEV_MOUSE_MOVE || ev->kind == DARWIN_VEV_MOUSE_DRAG) {
        uint32_t ev_num = (uint32_t)((ev->kind == DARWIN_VEV_MOUSE_DOWN) ? ++ws->mouse_event_number : ws->mouse_event_number);
        off = tlv_i32(out, off, 0x00, ev_num);
        if (ev->kind == DARWIN_VEV_MOUSE_DOWN) {
            if (ev->click_count > 0) {
                ws->click_state = ev->click_count;
            } else {
                double dcx = ev->x - ws->last_click_x;
                double dcy = ev->y - ws->last_click_y;
                if (dcx < 0.0) dcx = -dcx;
                if (dcy < 0.0) dcy = -dcy;
                uint64_t dt = (time_ns >= ws->last_click_ns) ? (time_ns - ws->last_click_ns) : UINT64_MAX;
                if (ws->last_click_wid == wid && ws->last_click_button == ev->button &&
                    dt <= UINT64_C(500000000) && dcx <= 4.0 && dcy <= 4.0) {
                    ws->click_state = (ws->click_state < 3u) ? (ws->click_state + 1u) : 3u;
                } else {
                    ws->click_state = 1u;
                }
            }
            ws->last_click_ns = time_ns;
            ws->last_click_x = ev->x;
            ws->last_click_y = ev->y;
            ws->last_click_button = ev->button;
            ws->last_click_wid = wid;
            off = tlv_i32(out, off, 0x01, ws->click_state);
        } else if (ev->kind == DARWIN_VEV_MOUSE_UP) {
            uint32_t cc = ev->click_count ? ev->click_count : (ws->click_state ? ws->click_state : 1u);
            off = tlv_i32(out, off, 0x01, cc);
        }
        if (ev->kind == DARWIN_VEV_MOUSE_DOWN || ev->kind == DARWIN_VEV_MOUSE_DRAG)
            off = tlv_i32(out, off, 0x02, 0xffu);       // pressure
        off = tlv_i32(out, off, 0x03, ev->button);      // button number
        if (ev->kind == DARWIN_VEV_MOUSE_MOVE || ev->kind == DARWIN_VEV_MOUSE_DRAG) {
            double rdx = ev->dx, rdy = ev->dy;
            if (rdx == 0.0 && rdy == 0.0 && ws->last_pointer_valid && ws->last_pointer_wid == wid) {
                rdx = ev->x - ws->last_pointer_x;
                rdy = ev->y - ws->last_pointer_y;
            }
            off = tlv_i32(out, off, 0x04, (uint32_t)(int32_t)rdx); // deltaX
            off = tlv_i32(out, off, 0x05, (uint32_t)(int32_t)rdy); // deltaY
        }
        ws->last_pointer_valid = 1;
        ws->last_pointer_x = ev->x;
        ws->last_pointer_y = ev->y;
        ws->last_pointer_wid = wid;
        off = tlv_i32(out, off, 0x5b, wid);             // window under mouse pointer
    } else if (ev->kind == DARWIN_VEV_KEY_DOWN || ev->kind == DARWIN_VEV_KEY_UP ||
               ev->kind == DARWIN_VEV_WINDOW_CLOSE || ev->kind == DARWIN_VEV_TEXT_INPUT) {
        uint32_t ch = (ev->kind == DARWIN_VEV_TEXT_INPUT)
                          ? (ev->unicode & 0xffffu)
                          : ws_macos_key_to_char(eff_keycode, eff_mods);
        uint32_t kc = (ev->kind == DARWIN_VEV_TEXT_INPUT) ? ws_char_to_macos_keycode(ch) : eff_keycode;
        off = tlv_i32(out, off, 0x09, kc);              // keycode (kVK_*)
        off = tlv_i32(out, off, 0x08, 0u);              // autorepeat
        off = tlv_i32(out, off, 0x4c, 0xfcu);           // char_set
        off = tlv_i32(out, off, 0x4d, ch);              // char_code
        off = tlv_i32(out, off, 0x4e, ch);              // orig_char_code
        off = tlv_i32(out, off, 0x52, ch);              // unicode_char
        if (wid) off = tlv_i32(out, off, 0x5b, wid);    // target window id
    } else if (ev->kind == DARWIN_VEV_SCROLL) {
        // Negate Wayland/Linux convention (positive = down/right) to macOS CGEvent (positive = up/left).
        int32_t dy = (int32_t)(-ev->scroll_y);
        int32_t dx = (int32_t)(-ev->scroll_x);
        off = tlv_i32(out, off, 0x0b, (uint32_t)dy);    // delta axis 1 (Y)
        off = tlv_i32(out, off, 0x0c, (uint32_t)dx);    // delta axis 2 (X)
        off = tlv_i32(out, off, 0x58, 1u);              // is_continuous
        off = tlv_i32(out, off, 0x60, (uint32_t)dy);    // point delta axis 1 (Y)
        off = tlv_i32(out, off, 0x61, (uint32_t)dx);    // point delta axis 2 (X)
        if (ev->scroll_phase) off = tlv_i32(out, off, 0x63, ev->scroll_phase);
        if (ev->momentum_phase) off = tlv_i32(out, off, 0x7b, ev->momentum_phase);
        off = tlv_i32(out, off, 0x5b, wid);
    } else if (ev->kind == DARWIN_VEV_MAGNIFY || ev->kind == DARWIN_VEV_ROTATE) {
        uint32_t phase = ev->scroll_phase ? ev->scroll_phase : 4u; // NSEventPhaseChanged
        float val_f = (float)ev->dx;
        uint32_t val_bits = 0;
        memcpy(&val_bits, &val_f, sizeof(val_bits));
        off = tlv_i32(out, off, 0x6e, phase);           // gesture phase
        off = tlv_i32(out, off, 0x71, val_bits);        // magnification / rotation float
        off = tlv_i32(out, off, 0x5b, wid);
    } else if (ev->kind == DARWIN_VEV_SMART_MAGNIFY) {
        off = tlv_i32(out, off, 0x5b, wid);
    }
    return off;
}

static uint32_t ws_alloc_port(DarwinAbiState *state, uint8_t kind) {
    uint32_t name = darwin_receive_port(state, 0, 0, 0);
    DarwinPort *port = darwin_port(state, name);
    if (!port) return 0;
    port->kind = kind;
    port->send_refs = 1;
    return name;
}

uint32_t darwin_windowserver_port(DarwinAbiState *state) {
    return ws_alloc_port(state, DARWIN_PORT_WINDOWSERVER);
}

uint32_t darwin_carenderserver_port(DarwinAbiState *state) {
    return ws_alloc_port(state, DARWIN_PORT_CARENDERSERVER);
}

static uint32_t ws_alloc_shmem_port(KernelTask *task, uint64_t size) {
    Instance *instance = task->process->instance;
    if (!instance) return 0;
    int64_t handle = -1;
    if (host_memory_create(size, &handle)) return 0;
    void *view = host_memory_map(handle, size);
    int error = view ? host_memory_grow(handle, view, 0, size) : -LINUX_ENOMEM;
    if (view) host_memory_unmap(view, size);
    KernelObjectKey key = {0};
    KernelObjectId object = {0};
    if (!error)
        error = kernel_instance_register_darwin_backing(
            instance, KERNEL_OBJECT_DARWIN_MEMORY, handle, size, &key, &object);
    host_memory_close(handle);
    if (error) return 0;
    uint32_t name = darwin_receive_port(kernel_darwin_state(task->process), 0, 0, 0);
    DarwinPort *port = darwin_port(kernel_darwin_state(task->process), name);
    if (!port) return 0;
    port->kind = DARWIN_PORT_MEMORY_ENTRY;
    port->send_refs = 1;
    port->object = object;
    return name;
}

static void put_ndr(unsigned char dst[8]) {
    static const unsigned char kNdr[8] = {0, 0, 0, 0, 1, 0, 0, 0};
    memcpy(dst, kNdr, 8);
}

static size_t ws_build_virtual_display_blob(unsigned char *out, size_t cap,
                                            uint32_t width, uint32_t height) {
    // Minimal SkyLight CGSDisplayState blob: 1 online/active/main virtual display
    // (0x100 header + 1 x 132-byte mode entry + 67-byte display footer = 455 bytes).
    enum { BLOB_SIZE = 0x100 + 132 + 67 };
    if (cap < BLOB_SIZE) return 0;
    memset(out, 0, BLOB_SIZE);

    uint32_t u32;
    double f64;
    float f32;
    // Global header (0x00..0x37)
    u32 = WS_VIRTUAL_DISPLAY_GEN; memcpy(out + 0x04, &u32, 4);
    u32 = 0x14; memcpy(out + 0x0c, &u32, 4);
    u32 = 0x08; memcpy(out + 0x10, &u32, 4);
    u32 = 1;    memcpy(out + 0x14, &u32, 4); // active_display_count = 1
    u32 = 1;    memcpy(out + 0x20, &u32, 4); // total_display_count = 1
    u32 = 6;    memcpy(out + 0x24, &u32, 4);
    u32 = 1;    memcpy(out + 0x28, &u32, 4); // main_display_id = 1

    // Display 0 record (0x38..0xff)
    u32 = 1;      memcpy(out + 0x38, &u32, 4); // display_id = 1
    u32 = 0x14;   memcpy(out + 0x44, &u32, 4);
    u32 = 0x0610; memcpy(out + 0x54, &u32, 4); // vendor (Apple)
    u32 = 0xa04e; memcpy(out + 0x58, &u32, 4); // model
    u32 = 1;      memcpy(out + 0x5c, &u32, 4); // serial
    static const unsigned char kUuid[16] = {
        0x56, 0x4d, 0x49, 0x41, 0x00, 0x01, 0x40, 0x00,
        0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
    };
    memcpy(out + 0x60, kUuid, 16);

    uint32_t scale = (uint32_t)kernel_darwin_windowserver_scale();
    uint32_t pix_w = width * scale;
    uint32_t pix_h = height * scale;

    // Bounds, usable bounds (points), pixel bounds (0x70, 0x90, 0xb0)
    f64 = (double)width;  memcpy(out + 0x80, &f64, 8);
    f64 = (double)height; memcpy(out + 0x88, &f64, 8);
    f64 = (double)width;  memcpy(out + 0xa0, &f64, 8);
    f64 = (double)height; memcpy(out + 0xa8, &f64, 8);
    f64 = (double)pix_w;  memcpy(out + 0xc0, &f64, 8);
    f64 = (double)pix_h;  memcpy(out + 0xc8, &f64, 8);
    // Physical size in mm (0xd0)
    f64 = 508.0; memcpy(out + 0xd0, &f64, 8);
    f64 = 286.0; memcpy(out + 0xd8, &f64, 8);

    // Status flags (online, active, main, builtin, etc.)
    static const unsigned char kFlags[17] = {
        0x01, 0x00, 0x01, 0x01, 0x00, 0x00, 0x01, 0x00,
        0x01, 0x00, 0x01, 0x00, 0x00, 0x01, 0x01, 0x00, 0x01,
    };
    memcpy(out + 0xe0, kFlags, sizeof(kFlags));
    u32 = 1; memcpy(out + 0xfc, &u32, 4); // mode_count = 1

    // Mode 0 (0x100..0x183, 132 bytes)
    unsigned char *m = out + 0x100;
    u32 = 4;            memcpy(m + 0x00, &u32, 4);
    u32 = 0;            memcpy(m + 0x04, &u32, 4); // mode_id = 0
    u32 = 0;            memcpy(m + 0x08, &u32, 4);
    u32 = 1;            memcpy(m + 0x0c, &u32, 4); // usable
    u32 = 3;            memcpy(m + 0x10, &u32, 4);
    f32 = 60.0f;        memcpy(m + 0x14, &f32, 4); // refresh = 60 Hz
    u32 = pix_w;        memcpy(m + 0x18, &u32, 4); // pixel width
    u32 = pix_h;        memcpy(m + 0x1c, &u32, 4); // pixel height
    u32 = width;        memcpy(m + 0x20, &u32, 4); // point width
    u32 = height;       memcpy(m + 0x24, &u32, 4); // point height
    u32 = pix_w * 4u;   memcpy(m + 0x28, &u32, 4); // bytes_per_row
    f32 = (float)scale; memcpy(m + 0x34, &f32, 4); // scale (1.0 or 2.0 Retina)
    memcpy(m + 0x38, "--------RRRRRRRRGGGGGGGGBBBBBBBB", 32);
    m[0x59] = 8;
    m[0x5d] = 32;
    m[0x61] = 8;
    m[0x65] = 3;
    m[0x6a] = 1;
    m[0x6e] = 8;
    m[0x72] = 1;
    m[0x7e] = 1;
    f32 = 60.0f;        memcpy(m + 0x7f, &f32, 4);

    // 67-byte display footer (0x184..0x1c6)
    unsigned char *f = out + 0x100 + 132;
    u32 = 0;            memcpy(f + 0x00, &u32, 4); // current_mode_index = 0
    u32 = 8;            memcpy(f + 0x04, &u32, 4);
    u32 = 1;            memcpy(f + 0x08, &u32, 4);
    f64 = 100.0;        memcpy(f + 0x18, &f64, 8);
    f64 = 100.0;        memcpy(f + 0x28, &f64, 8);
    f32 = (float)scale; memcpy(f + 0x30, &f32, 4);
    u32 = 0x21;   memcpy(f + 0x34, &u32, 4);
    return BLOB_SIZE;
}

int darwin_windowserver_rpc(KernelTask *task, uint64_t send_address,
                            uint64_t receive_address, uint32_t local, uint32_t id,
                            uint32_t sent, uint32_t capacity) {
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinWindowServer *ws = ws_state(state);
    const GuestMemory *memory = task->process->memory;
    unsigned char reply[128];
    memset(reply, 0, sizeof(reply));
    size_t msg_size = 0;

    if (id == WS_MIG_CONNECT) {
        // Returns 1 port descriptor (server/connection port).
        uint32_t conn_port = ws_alloc_port(state, DARWIN_PORT_WINDOWSERVER);
        if (!conn_port) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 40,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {
            .name = conn_port,
            .disposition = MACH_PORT_SEND_DISP,
            .type = 0,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        msg_size = 40;
    } else if (id == WS_MIG_GET_PORT_A || id == WS_MIG_GET_PORT_B) {
        // Returns 1 memory-entry port descriptor (e.g. SLSPackagesSessionShmem).
        uint32_t mp = ws_alloc_shmem_port(task, 262144);
        if (!mp) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 40,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {
            .name = mp,
            .disposition = MACH_PORT_SEND_DISP,
            .type = 0,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        msg_size = 40;
    } else if (id == WS_MIG_NEW_CONNECTION) {
        // SLSNewConnection (32000 -> 32100, 64 bytes): 1 conn port + 1 shmem port + NDR + cid.
        // Record the client's event receive port from request descriptor 0 (offset 28).
        if (sent >= 40) {
            uint32_t client_ev_port = 0;
            if (!guest_copy_in(memory, send_address + 28, &client_ev_port, sizeof(client_ev_port)) && client_ev_port)
                ws->event_port = client_ev_port;
        }
        uint32_t p0 = ws_alloc_port(state, DARWIN_PORT_WINDOWSERVER);
        uint32_t p1 = ws_alloc_shmem_port(task, 262144);
        if (!p0 || !p1) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 64,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 2;
        DarwinMachPortDescriptor pd0 = {.name = p0, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        DarwinMachPortDescriptor pd1 = {.name = p1, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        uint32_t cid = WS_VIRTUAL_CID;
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd0, sizeof(pd0));
        memcpy(reply + 40, &pd1, sizeof(pd1));
        put_ndr(reply + 52);
        memcpy(reply + 60, &cid, sizeof(cid));
        msg_size = 64;
    } else if (id == WS_MIG_ADD_SURFACE) {
        // CGSAddSurface / SLSAddSurface (30090 -> 30190, 40 bytes): NDR + RetCode(0) + surfaceID.
        uint32_t sid = ws->next_surface_id++;
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = 40,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &sid, sizeof(sid));
        msg_size = 40;
    } else if (id == WS_MIG_GET_SURFACE_BOUNDS) {
        // CGSGetSurfaceBounds / SLSGetSurfaceBounds (30101 -> 30201, 52 bytes):
        // NDR + RetCode(0) + 16-byte bounds rect (zeroed; AppKit updates via CGSSetSurfaceBounds).
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = 52,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        msg_size = 52;
    } else if (id == WS_MIG_ADD_COLOR_SPACE) {
        // CGSColorSpaceRegistryAddColorSpace (32053 -> 32153, 40 bytes):
        // Request is a 56-byte complex Mach message with 1 OOL descriptor (serialized CGColorSpace plist).
        // Return kCGColorSpaceSRGB's CoreGraphics identifier (0xdf7d28d9) so CGSColorSpaceRegistryCopyColorSpace's
        // CGColorSpaceGetIdentifier(cs) == cs_id check succeeds.
        uint32_t cs_id = 0xdf7d28d9u;
        ws->last_cs_id = cs_id;
        if (sent >= 44) {
            DarwinMachOolDescriptor ool_in;
            if (!guest_copy_in(memory, send_address + 28, &ool_in, sizeof(ool_in)) &&
                ool_in.address && ool_in.size > 0 && ool_in.size <= (1u << 20)) {
                unsigned char *copy = malloc(ool_in.size);
                if (copy && !guest_copy_in(memory, ool_in.address, copy, ool_in.size)) {
                    size_t slot = cs_id % DARWIN_WS_COLOR_SPACES;
                    free(ws->color_spaces[slot].bytes);
                    ws->color_spaces[slot].id = cs_id;
                    ws->color_spaces[slot].len = ool_in.size;
                    ws->color_spaces[slot].bytes = copy;
                } else {
                    free(copy);
                }
            }
        }
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = 40,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &cs_id, sizeof(cs_id));
        msg_size = 40;
    } else if (id == WS_MIG_COPY_COLOR_SPACE) {
        // CGSColorSpaceRegistryCopyColorSpace (32054 -> 32154, 56 bytes):
        // 1 OOL descriptor holding the serialized CGColorSpace plist + NDR + uint32_t byte_len.
        uint32_t req_id = 0;
        if (sent >= 36) (void)guest_copy_in(memory, send_address + 32, &req_id, sizeof(req_id));
        const DarwinWindowServerColorSpace *ent = NULL;
        for (size_t i = 0; i < DARWIN_WS_COLOR_SPACES; ++i) {
            if (ws->color_spaces[i].bytes && ws->color_spaces[i].id == req_id) {
                ent = &ws->color_spaces[i];
                break;
            }
        }
        if (!ent) {
            for (size_t i = 0; i < DARWIN_WS_COLOR_SPACES; ++i) {
                if (ws->color_spaces[i].bytes) { ent = &ws->color_spaces[i]; break; }
            }
        }
        static const unsigned char kDefaultSrgbPlist[61] = {
            0x62, 0x70, 0x6c, 0x69, 0x73, 0x74, 0x30, 0x30, 0x5f, 0x10, 0x11, 0x6b,
            0x43, 0x47, 0x43, 0x6f, 0x6c, 0x6f, 0x72, 0x53, 0x70, 0x61, 0x63, 0x65,
            0x53, 0x52, 0x47, 0x42, 0x08, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
            0x01, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00,
            0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
            0x1c,
        };
        const unsigned char *src_bytes = (ent && ent->bytes && ent->len > 0) ? ent->bytes : kDefaultSrgbPlist;
        uint32_t ool_size = (ent && ent->bytes && ent->len > 0) ? ent->len : (uint32_t)sizeof(kDefaultSrgbPlist);
        uint64_t ool_addr = 0;
        if (ool_size > 0) {
            uint64_t alloc_len = (ool_size + memory->page_size - 1) & ~(memory->page_size - 1);
            GuestSyscall map = {.number = 222, .args = {0, alloc_len, 3, 0x22, UINT64_MAX, 0}};
            int64_t base = kernel_darwin_linux_syscall(task, &map).value;
            if (base > 0 && !guest_copy_out(memory, (uint64_t)base, src_bytes, ool_size)) {
                ool_addr = (uint64_t)base;
            } else {
                ool_size = 0;
            }
        }
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 56,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachOolDescriptor ool = {
            .address = ool_addr,
            .deallocate = 0,
            .copy = 1,
            .type = 1,
            .size = ool_size,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &ool, sizeof(ool));
        put_ndr(reply + 44);
        memcpy(reply + 52, &ool_size, sizeof(ool_size));
        msg_size = 56;
    } else if (id == WS_MIG_GET_SURFACE_COLOR_PROFILE) {
        // SLSCopySurfaceColorSpace (30255 -> 30355, 40 bytes): NDR + RetCode(0) + colorSpaceID.
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = 40,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t cs_id = ws->last_cs_id;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &cs_id, sizeof(cs_id));
        msg_size = 40;
    } else if (id == WS_MIG_NEW_WINDOW) {
        // SLSNewWindowWithOpaqueShapeAndContext (30263 -> 30363, 68 bytes):
        // 1 window shmem port + NDR + wid + cid + flags(0x00030007, 1, token).
        uint32_t win_port = ws_alloc_shmem_port(task, 65536);
        if (!win_port) return DARWIN_KERN_NO_SPACE;
        uint32_t wid = ws->next_wid++;
        ws->active_wid = wid;
        kernel_darwin_windowserver_set_active_wid(wid);
        (void)ws_register_window(ws, wid);
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 68,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {.name = win_port, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        uint32_t cid = WS_VIRTUAL_CID;
        uint32_t f0 = 0x00030007u, f1 = 1u, token = 0xdf7d28d9u ^ wid;
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        put_ndr(reply + 40);
        memcpy(reply + 48, &wid, sizeof(wid));
        memcpy(reply + 52, &cid, sizeof(cid));
        memcpy(reply + 56, &f0, sizeof(f0));
        memcpy(reply + 60, &f1, sizeof(f1));
        memcpy(reply + 64, &token, sizeof(token));
        msg_size = 68;
    } else if (id == WS_MIG_SESSION) {
        // Returns 1 port descriptor (session port) + NDR + cid + pad + flag(1).
        uint32_t sess_port = ws_alloc_port(state, DARWIN_PORT_WINDOWSERVER);
        if (!sess_port) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 60,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {
            .name = sess_port,
            .disposition = MACH_PORT_SEND_DISP,
            .type = 0,
        };
        uint32_t cid = WS_VIRTUAL_CID;
        uint32_t zero = 0;
        uint32_t active = 1;
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        put_ndr(reply + 40);
        memcpy(reply + 48, &cid, sizeof(cid));
        memcpy(reply + 52, &zero, sizeof(zero));
        memcpy(reply + 56, &active, sizeof(active));
        msg_size = 60;
    } else if (id == WS_MIG_DISPLAY_SHMEM || id == WS_MIG_GLOBAL_SHMEM) {
        // Returns 2 (display shmem) or 3 (global shmem) memory-entry port descriptors.
        uint32_t desc_count = (id == WS_MIG_DISPLAY_SHMEM) ? 2u : 3u;
        msg_size = 28u + desc_count * sizeof(DarwinMachPortDescriptor);
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = (uint32_t)msg_size,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        for (uint32_t i = 0; i < desc_count; ++i) {
            uint32_t mp = ws_alloc_shmem_port(task, 262144);
            if (!mp) return DARWIN_KERN_NO_SPACE;
            DarwinMachPortDescriptor pd = {
                .name = mp,
                .disposition = MACH_PORT_SEND_DISP,
                .type = 0,
            };
            memcpy(reply + 28 + i * sizeof(pd), &pd, sizeof(pd));
        }
    } else if (id == WS_MIG_DISPLAY_LIST) {
        // Request: header (24) + NDR (8) + uint32_t req_gen + uint32_t flags (40 bytes).
        uint32_t req_gen = 0;
        if (sent >= 36) {
            unsigned char req_buf[40];
            size_t copy_len = sent < sizeof(req_buf) ? sent : sizeof(req_buf);
            if (!guest_copy_in(memory, send_address, req_buf, copy_len) && copy_len >= 36)
                memcpy(&req_gen, req_buf + 32, sizeof(req_gen));
        }
        uint64_t ool_addr = 0;
        uint32_t ool_size = 0;
        if (req_gen != WS_VIRTUAL_DISPLAY_GEN) {
            unsigned char blob[512];
            ool_size = (uint32_t)ws_build_virtual_display_blob(blob, sizeof(blob), 1920, 1080);
            uint64_t alloc_len = (ool_size + memory->page_size - 1) & ~(memory->page_size - 1);
            GuestSyscall map = {
                .number = 222,
                .args = {0, alloc_len, 3, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, UINT64_MAX, 0},
            };
            int64_t base = kernel_darwin_linux_syscall(task, &map).value;
            if (base < 0) return DARWIN_KERN_NO_SPACE;
            ool_addr = (uint64_t)base;
            if (guest_copy_out(memory, ool_addr, blob, ool_size)) return DARWIN_KERN_INVALID_ADDRESS;
        }
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 56,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachOolDescriptor ool = {
            .address = ool_addr,
            .deallocate = ool_size ? 1u : 0u,
            .copy = 1,
            .pad = 0,
            .type = 1, // MACH_MSG_OOL_DESCRIPTOR
            .size = ool_size,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &ool, sizeof(ool));
        put_ndr(reply + 44);
        memcpy(reply + 52, &ool_size, sizeof(ool_size));
        msg_size = 56;
    } else if (id == 0x75a5) {
        // GetPortStreamOutofline (30117 -> 30217, 56 bytes): drain pending DarwinVirtualEvents
        // as SkyLight CGSDatagramReadStream records ([uint32 kind=0, uint32 len, modern TLV bytes]).
        enum { MAX_BATCH = 32, MAX_REC = 248, MAX_DGRAM = 8 + MAX_REC };
        unsigned char batch[MAX_BATCH * MAX_DGRAM];
        uint32_t total = 0;
        uint64_t now_ns = (uint64_t)kernel_clock_monotonic_ns();
        DarwinVirtualEvent ev;
        while (total + MAX_DGRAM <= sizeof(batch) && kernel_darwin_windowserver_peek_event(&ev)) {
            if (ws->next_wid == 1000) break; // wait until at least one NSWindow exists
            uint32_t target_wid = ws->active_wid;
            if (ev.win_id > 0x40000001u) {
                target_wid = ev.win_id - 0x40000000u;
                if (!ws_find_window(ws, target_wid)) {
                    // Drop stale event for destroyed/unknown window to avoid head-of-line deadlock.
                    (void)kernel_darwin_windowserver_pop_event(&ev);
                    continue;
                }
            }
            if (!kernel_darwin_windowserver_pop_event(&ev)) break;
            unsigned char rec[MAX_REC];
            size_t rlen = darwin_windowserver_encode_sls_event(ws, &ev, target_wid, WS_VIRTUAL_CID, now_ns, rec);
            if (!rlen || rlen > MAX_REC) continue;
            uint32_t kind = 0;
            uint32_t len = (uint32_t)rlen;
            memcpy(batch + total + 0, &kind, 4);
            memcpy(batch + total + 4, &len, 4);
            memcpy(batch + total + 8, rec, rlen);
            total += 8u + len;
        }
        uint64_t ool_addr = 0;
        if (total > 0) {
            uint64_t alloc_len = (total + memory->page_size - 1) & ~(memory->page_size - 1);
            GuestSyscall map = {
                .number = 222,
                .args = {0, alloc_len, 3, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, UINT64_MAX, 0},
            };
            int64_t base = kernel_darwin_linux_syscall(task, &map).value;
            if (base > 0 && !guest_copy_out(memory, (uint64_t)base, batch, total)) {
                ool_addr = (uint64_t)base;
            } else {
                total = 0;
            }
        }
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 56,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachOolDescriptor ool = {
            .address = ool_addr,
            .deallocate = total ? 1u : 0u,
            .copy = 1,
            .type = 1,
            .size = total,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &ool, sizeof(ool));
        put_ndr(reply + 44);
        memcpy(reply + 52, &total, sizeof(total));
        msg_size = 56;
    } else if (id == 0x7158) {
        // 29016 -> 29116: CGSSessionCopyCurrentDictionary — return active console session plist
        // so System Settings and other GUI apps see an active console login session.
        uint32_t audit[8] = {0};
        darwin_audit_token(task, audit);
        char plist[768];
        int plen = snprintf(
            plist, sizeof(plist),
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>\n"
            "<plist version=\"1.0\"><dict>\n"
            "<key>CGSSessionUniqueSessionUUID</key><string>EEC7F1C6-3F0F-439F-B941-BB9E88F8803E</string>\n"
            "<key>kCGSSessionAuditIDKey</key><integer>100001</integer>\n"
            "<key>kCGSSessionGroupIDKey</key><integer>%u</integer>\n"
            "<key>kCGSSessionLoginwindowSafeLogin</key><false/>\n"
            "<key>kCGSSessionOnConsoleKey</key><true/>\n"
            "<key>kCGSSessionSystemSafeBoot</key><false/>\n"
            "<key>kCGSSessionUserIDKey</key><integer>%u</integer>\n"
            "<key>kCGSSessionUserNameKey</key><string>root</string>\n"
            "<key>kCGSessionLoginDoneKey</key><true/>\n"
            "<key>kCGSessionLongUserNameKey</key><string>System Administrator</string>\n"
            "<key>kSCSecuritySessionID</key><integer>100001</integer>\n"
            "</dict></plist>\n",
            audit[2], audit[1]);
        uint32_t total = (plen > 0 && (size_t)plen < sizeof(plist)) ? (uint32_t)plen : 0u;
        uint64_t ool_addr = 0;
        if (total > 0) {
            uint64_t alloc_len = (total + memory->page_size - 1) & ~(memory->page_size - 1);
            GuestSyscall map = {
                .number = 222,
                .args = {0, alloc_len, 3, 0x22 /* MAP_PRIVATE | MAP_ANONYMOUS */, UINT64_MAX, 0},
            };
            int64_t base = kernel_darwin_linux_syscall(task, &map).value;
            if (base > 0 && !guest_copy_out(memory, (uint64_t)base, plist, total)) {
                ool_addr = (uint64_t)base;
            } else {
                total = 0;
            }
        }
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 56,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachOolDescriptor ool = {
            .address = ool_addr,
            .deallocate = total ? 1u : 0u,
            .copy = 1,
            .type = 1,
            .size = total,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &ool, sizeof(ool));
        put_ndr(reply + 44);
        memcpy(reply + 52, &total, sizeof(total));
        msg_size = 56;
    } else if (id == 0x76f8 || id == 0x7d36 || id == 0x75e6 ||
               id == 0x7675 || id == 0x7758) {
        // Complex replies returning an empty OOL buffer (56 bytes, or 64 bytes for 30552).
        msg_size = (id == 0x7758) ? 64u : 56u;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = (uint32_t)msg_size,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachOolDescriptor ool = {.copy = 1, .type = 1};
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &ool, sizeof(ool));
        put_ndr(reply + 44);
    } else if (id == 0x7627) {
        // 30247 -> 30347 (60 bytes): menu bar height (24.0f) + virtual screen dims.
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 60, .local_port = local, .id = (int32_t)(id + 100),
        };
        float f0 = 24.0f, f1 = 1080.0f, f2 = 1920.0f;
        uint32_t u0 = 0, u1 = 1, u2 = 2;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &f0, 4);
        memcpy(reply + 40, &f1, 4);
        memcpy(reply + 44, &f2, 4);
        memcpy(reply + 48, &u0, 4);
        memcpy(reply + 52, &u1, 4);
        memcpy(reply + 56, &u2, 4);
        msg_size = 60;
    } else if (id == 0x76a2) {
        // 30370 -> 30470 (52 bytes): SLSGetDisplayForRect — record window screen rect
        // (4 little-endian doubles at request offset 0x20..0x3f) and return virtual display UUID.
        if (sent >= 64) {
            double rect[4] = {0};
            if (!guest_copy_in(memory, send_address + 32, rect, sizeof(rect)) &&
                rect[2] > 0.0 && rect[3] > 0.0) {
                // Match the window this rect belongs to: prefer the earliest uninitialized
                // window (FIFO creation/orderFront order), then matching dimensions, else active.
                WsWindow *win = NULL, *uninit = NULL, *sized = NULL;
                for (size_t i = 0; i < DARWIN_WS_WINDOWS; ++i) {
                    if (!ws->windows[i].active) continue;
                    if (ws->windows[i].w == 0.0 && !uninit) uninit = &ws->windows[i];
                    if (ws->windows[i].w == rect[2] && ws->windows[i].h == rect[3]) sized = &ws->windows[i];
                }
                if (uninit) win = uninit;
                else if (sized) win = sized;
                else win = ws_find_window(ws, ws->active_wid);
                if (win) {
                    win->x = rect[0];
                    win->y = rect[1];
                    win->w = rect[2];
                    win->h = rect[3];
                    kernel_darwin_windowserver_set_window_logical_size(win->wid, (uint32_t)rect[2], (uint32_t)rect[3]);
                }
            }
        }
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 52, .local_port = local, .id = (int32_t)(id + 100),
        };
        static const unsigned char kUuid[16] = {
            0x56, 0x4d, 0x49, 0x41, 0x00, 0x01, 0x40, 0x00,
            0x80, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, kUuid, 16);
        msg_size = 52;
    } else if (id == 0x7640 || id == 0x76a5 || id == 0x75a7 || id == 0x763e ||
               id == 0x75e0 || id == 0x76e9 || id == 0x7759 || id == 0x776d ||
               id == 0x7667 || id == 0x7d03) {
        // 40-byte simple MIG replies (NDR + rc=0 + uint32_t value).
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 40, .local_port = local, .id = (int32_t)(id + 100),
        };
        uint32_t val = (id == 0x7640 || id == 0x76a5) ? 1u : 0u;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &val, 4);
        msg_size = 40;
    } else if (id == 0x76ed || id == 0x7d3f) {
        // 44-byte simple MIG replies.
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 44, .local_port = local, .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        msg_size = 44;
    } else {
        // Generic MIG status reply (KERN_SUCCESS = 0) so unknown SkyLight queries degrade cleanly.
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = 36,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        msg_size = 36;
    }

    uint32_t trailer[2] = {0, 8};
    memcpy(reply + msg_size, trailer, sizeof(trailer));
    if (capacity < msg_size + sizeof(trailer)) return 0x10004004; // MACH_RCV_TOO_LARGE
    return guest_copy_out(memory, receive_address, reply, msg_size + sizeof(trailer))
               ? DARWIN_KERN_INVALID_ADDRESS
               : DARWIN_KERN_SUCCESS;
}

int darwin_carenderserver_rpc(KernelTask *task, uint64_t send_address,
                              uint64_t receive_address, uint32_t local, uint32_t id,
                              uint32_t sent, uint32_t capacity) {
    (void)send_address;
    (void)sent;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinWindowServer *ws = ws_state(state);
    const GuestMemory *memory = task->process->memory;
    unsigned char reply[160];
    memset(reply, 0, sizeof(reply));
    size_t msg_size = 0;

    if (id == CA_MIG_REGISTER_CLIENT) {
        // _XRegisterClientV2 (40202 -> 40302, 120 bytes):
        // 2 port descriptors (client port + shmem port) + NDR + client_id + flags + 0 + uuid_len(37) + UUID.
        uint32_t p0 = ws_alloc_port(state, DARWIN_PORT_CARENDERSERVER);
        uint32_t p1 = ws_alloc_shmem_port(task, 65536);
        if (!p0 || !p1) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 120,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 2;
        DarwinMachPortDescriptor pd0 = {.name = p0, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        DarwinMachPortDescriptor pd1 = {.name = p1, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        uint32_t client_id = ws->next_ca_client_id++;
        ca_record_client(ws, p0, client_id);
        uint32_t flags = 0x019du;
        uint32_t zero = 0;
        uint32_t uuid_len = 37;
        static const char kUuid[37] = "564D4941-0001-4000-8000-000000000001";
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd0, sizeof(pd0));
        memcpy(reply + 40, &pd1, sizeof(pd1));
        put_ndr(reply + 52);
        memcpy(reply + 60, &client_id, 4);
        memcpy(reply + 64, &flags, 4);
        memcpy(reply + 68, &zero, 4);
        memcpy(reply + 72, &uuid_len, 4);
        memcpy(reply + 76, kUuid, sizeof(kUuid));
        msg_size = 120;
    } else if (id == CA_MIG_CREATE_CONTEXT) {
        // _XCreateContext (40208 -> 40308, 56 bytes): 1 context port + NDR + context_id + flags.
        uint32_t ctx_port = ws_alloc_port(state, DARWIN_PORT_CARENDERSERVER);
        if (!ctx_port) return DARWIN_KERN_NO_SPACE;
        uint32_t ctx_id = ws->next_ca_context_id++;
        uint32_t flags = 0x019du;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 56,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachPortDescriptor pd = {.name = ctx_port, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, sizeof(desc_count));
        memcpy(reply + 28, &pd, sizeof(pd));
        put_ndr(reply + 40);
        memcpy(reply + 48, &ctx_id, 4);
        memcpy(reply + 52, &flags, 4);
        msg_size = 56;
    } else if (id == CA_MIG_GET_CLIENT_INFO) {
        // 40209 -> 40309 (112 bytes): 4 descriptors (2 empty OOL + 2 ports) + NDR + counts.
        uint32_t p0 = ws_alloc_port(state, DARWIN_PORT_CARENDERSERVER);
        if (!p0) return DARWIN_KERN_NO_SPACE;
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 112,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 4;
        DarwinMachOolDescriptor ool = {.copy = 1, .type = 1};
        DarwinMachPortDescriptor pd0 = {.name = p0, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        DarwinMachPortDescriptor pd1 = {.name = 0, .disposition = MACH_PORT_SEND_DISP, .type = 0};
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, 4);
        memcpy(reply + 28, &ool, sizeof(ool));
        memcpy(reply + 44, &ool, sizeof(ool));
        memcpy(reply + 60, &pd0, sizeof(pd0));
        memcpy(reply + 72, &pd1, sizeof(pd1));
        put_ndr(reply + 84);
        msg_size = 112;
    } else if (id == CA_MIG_GET_DISPLAYS) {
        // _CASGetDisplays (40231 -> 40331, 56 bytes): 1 OOL descriptor holding a CFPropertyList array
        // of display dictionaries + NDR + uint32_t data_len (matching ool.size).
        static const char kDisplaysPlist[] =
            "<?xml version=\"1.0\" encoding=\"UTF-8\"?>"
            "<plist version=\"1.0\"><array><dict>"
            "<key>kCADisplayClonedFrameCount</key><integer>0</integer>"
            "<key>kCADisplayDeviceName</key><string>primary</string>"
            "<key>kCADisplayDirtyFrameCount</key><integer>1</integer>"
            "<key>kCADisplayFrameCount</key><integer>1</integer>"
            "<key>kCADisplayId</key><integer>1</integer>"
            "<key>kCADisplayName</key><string>LCD</string>"
            "<key>kCADisplaySkippedClonedFrameCount</key><integer>0</integer>"
            "<key>kCADisplaySkippedFrameCount</key><integer>0</integer>"
            "</dict></array></plist>";
        const uint32_t plist_len = (uint32_t)(sizeof(kDisplaysPlist) - 1u);
        uint64_t map_size = memory->page_size ? memory->page_size : 16384u;
        GuestSyscall map = {.number = 222, .args = {0, map_size, 3, 2 | 0x20u, UINT64_MAX, 0}};
        int64_t mapped = kernel_darwin_linux_syscall(task, &map).value;
        if (mapped < 0) return DARWIN_KERN_NO_SPACE;
        if (guest_copy_out(memory, (uint64_t)mapped, kDisplaysPlist, plist_len)) {
            return DARWIN_KERN_INVALID_ADDRESS;
        }
        DarwinMachHeader hdr = {
            .bits = 0x80000000u | (18u << 8),
            .size = 56,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        uint32_t desc_count = 1;
        DarwinMachOolDescriptor ool = {
            .address = (uint64_t)mapped,
            .copy = 1,
            .type = 1,
            .size = plist_len,
        };
        memcpy(reply, &hdr, sizeof(hdr));
        memcpy(reply + 24, &desc_count, 4);
        memcpy(reply + 28, &ool, sizeof(ool));
        put_ndr(reply + 44);
        memcpy(reply + 52, &plist_len, 4);
        msg_size = 56;
    } else if (id == CA_MIG_QUERY_LIMITS_A) {
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 40, .local_port = local, .id = (int32_t)(id + 100),
        };
        uint32_t v = 16;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &v, 4);
        msg_size = 40;
    } else if (id == CA_MIG_QUERY_LIMITS_B) {
        DarwinMachHeader hdr = {
            .bits = 18u << 8, .size = 48, .local_port = local, .id = (int32_t)(id + 100),
        };
        uint32_t v0 = 0x4000, v1 = 0x4000, v2 = 0x8000;
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        memcpy(reply + 36, &v0, 4);
        memcpy(reply + 40, &v1, 4);
        memcpy(reply + 44, &v2, 4);
        msg_size = 48;
    } else {
        DarwinMachHeader hdr = {
            .bits = 18u << 8,
            .size = 36,
            .local_port = local,
            .id = (int32_t)(id + 100),
        };
        memcpy(reply, &hdr, sizeof(hdr));
        put_ndr(reply + 24);
        msg_size = 36;
    }

    uint32_t trailer[2] = {0, 8};
    memcpy(reply + msg_size, trailer, sizeof(trailer));
    if (capacity < msg_size + sizeof(trailer)) return 0x10004004;
    return guest_copy_out(memory, receive_address, reply, msg_size + sizeof(trailer))
               ? DARWIN_KERN_INVALID_ADDRESS
               : DARWIN_KERN_SUCCESS;
}

int darwin_windowserver_notify(KernelTask *task, uint64_t send_address,
                               uint32_t bits, uint32_t id, uint32_t sent) {
    DarwinWindowServer *ws = ws_state(kernel_darwin_state(task->process));
    const GuestMemory *memory = task->process->memory;
    if (id == 0x7638 && sent >= 40) {
        // SLSSetWindowContext (30264): bind window ID to CARenderServer client ID.
        uint32_t pair[2] = {0, 0};
        if (!guest_copy_in(memory, send_address + 32, pair, sizeof(pair))) {
            WsWindow *w = ws_register_window(ws, pair[0]);
            if (w) w->ca_client_id = pair[1];
        }
    } else if (id == 0x7560 && (bits & 0x80000000u) && sent >= 80) {
        // SLSSetWindowProperty (30048): extract kCGSWindowTitle bplist00 OOL string.
        DarwinMachOolDescriptor ool = {0};
        uint32_t wid = 0, key_len = 0;
        if (!guest_copy_in(memory, send_address + 28, &ool, sizeof(ool)) &&
            !guest_copy_in(memory, send_address + 52, &wid, sizeof(wid)) &&
            !guest_copy_in(memory, send_address + 60, &key_len, sizeof(key_len)) &&
            ool.type == 1 && ool.address && ool.size >= 10 && ool.size <= 1024 &&
            key_len >= 15 && key_len <= 32 && 64u + key_len <= sent) {
            char key[33] = {0};
            if (!guest_copy_in(memory, send_address + 64, key, key_len) &&
                strncmp(key, "kCGSWindowTitle", 15) == 0) {
                unsigned char plist[1024];
                if (!guest_copy_in(memory, ool.address, plist, ool.size)) {
                    char title[256];
                    if (ws_decode_bplist_string(plist, ool.size, title, sizeof(title))) {
                        WsWindow *w = ws_register_window(ws, wid);
                        if (w) snprintf(w->title, sizeof(w->title), "%s", title);
                        kernel_darwin_windowserver_notify_title(wid, title);
                    }
                }
            }
        }
    }
    return DARWIN_KERN_SUCCESS;
}

int darwin_carenderserver_notify(KernelTask *task, uint32_t server_port,
                                 uint64_t send_address, uint32_t bits,
                                 uint32_t id, uint32_t sent) {
    (void)id;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinWindowServer *ws = ws_state(state);
    const GuestMemory *memory = task->process->memory;
    uint32_t target_wid = ws->active_wid;
    uint32_t ca_cid = ca_lookup_client(ws, server_port);
    WsWindow *bound = ws_find_window_by_ca(ws, ca_cid);
    if (bound) target_wid = bound->wid;
    int presented = 0;
    if ((bits & 0x80000000u) && sent >= 28) {
        uint32_t desc_count = 0;
        if (!guest_copy_in(memory, send_address + 24, &desc_count, sizeof(desc_count))) {
            if (desc_count > 64) desc_count = 64;
            uint64_t off = 28;
            for (uint32_t i = 0; i < desc_count && off + 12 <= sent; ++i) {
                unsigned char desc[16];
                size_t avail = (sent - off) >= 16 ? 16 : 12;
                if (guest_copy_in(memory, send_address + off, desc, avail)) break;
                uint8_t dtype = desc[11];
                if (dtype == 0) {
                    // MACH_MSG_PORT_DESCRIPTOR (12 bytes): present any attached IOSurface port.
                    uint32_t pname = 0;
                    memcpy(&pname, desc, 4);
                    DarwinPort *p = darwin_port(state, pname);
                    if (p && p->kind == DARWIN_PORT_SURFACE) {
                        if (!kernel_darwin_surface_present_object_for_window(task, p->object, target_wid))
                            ++presented;
                    }
                    off += 12;
                } else if (dtype == 2) {
                    // MACH_MSG_OOL_PORTS_DESCRIPTOR (16 bytes): array of port names in guest memory.
                    uint64_t arr_va = 0;
                    uint32_t cnt = 0;
                    memcpy(&arr_va, desc, 8);
                    memcpy(&cnt, desc + 12, 4);
                    if (cnt > 64) cnt = 64;
                    for (uint32_t j = 0; j < cnt; ++j) {
                        uint32_t pname = 0;
                        if (guest_copy_in(memory, arr_va + (uint64_t)j * 4u, &pname, 4)) break;
                        DarwinPort *p = darwin_port(state, pname);
                        if (p && p->kind == DARWIN_PORT_SURFACE) {
                            if (!kernel_darwin_surface_present_object_for_window(task, p->object, target_wid))
                                ++presented;
                        }
                    }
                    off += 16;
                } else {
                    // OOL / OOL_VOLATILE / GUARDED_PORT descriptors are 16 bytes on LP64.
                    off += 16;
                }
            }
        }
    }
    if (!presented) (void)kernel_darwin_surface_present_dirty(task, target_wid);
    return DARWIN_KERN_SUCCESS;
}

int darwin_windowserver_has_event_port(DarwinAbiState *state) {
    return state->windowserver.event_port != 0;
}

void darwin_windowserver_poll_events(KernelTask *task, const DarwinHost *darwin) {
    if (!task || !task->process) return;
    DarwinAbiState *state = kernel_darwin_state(task->process);
    DarwinWindowServer *ws = ws_state(state);
    if (!ws->event_port || ws->next_wid == 1000) return;
    DarwinVirtualEvent next_ev;
    while (kernel_darwin_windowserver_peek_event(&next_ev)) {
        if (next_ev.win_id > 0x40000001u && !ws_find_window(ws, next_ev.win_id - 0x40000000u)) {
            (void)kernel_darwin_windowserver_pop_event(&next_ev);
            continue;
        }
        break;
    }
    if (!kernel_darwin_windowserver_peek_event(&next_ev)) return;
    DarwinPort *ep = darwin_port(state, ws->event_port);
    if (!ep || ep->kind != DARWIN_PORT_RECEIVE) return;
    // Only inject a wakeup notification when the client's event port is idle;
    // once SkyLight wakes up, CGSSnarfAndDispatchDatagrams drains all pending events via 0x75a5.
    if (ep->message_count > 0) return;
    DarwinMachPacket *pkt = calloc(1, sizeof(DarwinMachPacket));
    if (!pkt) return;
    pkt->header = (DarwinMachHeader){
        .bits = MACH_PORT_SEND_DISP << 8,
        .size = sizeof(DarwinMachHeader),
        .remote_port = 0,
        .local_port = ep->name,
        .voucher = 0,
        .id = 0x7100,
    };
    darwin_mach_enqueue(task, darwin, ep, pkt);
}
