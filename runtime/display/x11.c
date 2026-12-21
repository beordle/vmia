// In-host X11 display server on HostDisplayHal (display/x11.h).
// Pure C11, zero host/core headers: communicates exclusively through X11Io and HostDisplayHal.
#include "x11.h"
#include "core/snapshot/device.h"
#include "core/snapshot/snapshot.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef __wasm_simd128__
#include <wasm_simd128.h>
#endif

// ── Constants ────────────────────────────────────────────────────────────────

enum {
    X11_MAX_CLIENTS = 32,
    X11_MAX_WINDOWS = 2048,
    X11_MAX_PIXMAPS = 2048,
    X11_MAX_GCS     = 1024,
    X11_MAX_PICTS   = 2048,
    X11_MAX_GLYPHSETS = 256,
    X11_MAX_SHMS    = 256,
    X11_MAX_ATOMS   = 2048,
    X11_MAX_PROPS   = 32,
    X11_MAX_FDS     = 16,
    X11_MAX_WEBVIEWS = 32,
    X11_MAX_WV_REGS  = 8,
    X11_MAX_WV_SCRIPTS = 8,

    X11_ROOT_WIN    = 1u,
    X11_DEF_CMAP    = 2u,
    X11_VIS_RGB24   = 0x21u,
    X11_VIS_ARGB32  = 0x22u,

    X11_PICT_FMT_A1     = 1u,
    X11_PICT_FMT_A8     = 2u,
    X11_PICT_FMT_RGB24  = 3u,
    X11_PICT_FMT_ARGB32 = 4u,

    // Extension major opcodes
    EXT_GE      = 128,
    EXT_BIGREQ  = 130,
    EXT_SYNC    = 134,
    EXT_XFIXES  = 138,
    EXT_RENDER  = 139,
    EXT_RANDR   = 140,
    EXT_SHM     = 141,
    EXT_VMIA_GPU = 142,
    EXT_VMIA_WEBVIEW = 143,

    // Extension event/error bases
    EXT_RANDR_EVT = 89,
    EXT_SHM_EVT   = 65,
};

// ── Little-Endian Wire Helpers ───────────────────────────────────────────────

static inline uint16_t rd16(const uint8_t *p) { return (uint16_t)p[0] | ((uint16_t)p[1] << 8); }
static inline uint32_t rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}
static inline int16_t rds16(const uint8_t *p) { return (int16_t)rd16(p); }
static inline void wr16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); }
static inline void wr32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}
static inline size_t pad4(size_t n) { return (n + 3u) & ~(size_t)3u; }

// ── Data Structures ──────────────────────────────────────────────────────────

typedef struct {
    uint32_t atom;
    uint32_t type;
    uint8_t format; // 8, 16, 32
    uint8_t *data;
    size_t len;
} X11Prop;

typedef struct {
    int used;
    uint32_t id;
    uint32_t parent_id;
    int client_idx;
    int16_t x, y;
    uint16_t w, h;
    uint8_t depth;
    uint16_t cls; // 1=InputOutput, 2=InputOnly
    uint32_t visual;
    uint32_t event_mask;
    uint32_t bg_pixel;
    int override_redirect;
    int mapped;
    uint32_t z_order;
    int16_t first_child;  // intrusive per-parent child list (-1 = none) for O(children) composite & hit-test
    int16_t next_sibling; // next sibling slot index (-1 = end)
    int dirty;
    int32_t dirty_x0, dirty_y0, dirty_x1, dirty_y1;
    uint32_t last_present_ms;
    uint32_t host_win_id; // 0 if not a host toplevel/popup window
    uint32_t gpu_res;     // cached virtio-gpu dmabuf resource for zero-copy EXT_VMIA_GPU
    int16_t gpu_ox, gpu_oy;
    uint8_t gpu_pos_set;
    uint32_t *pixels;     // w * h ARGB8888 (BGRA bytes)
    int pixels_w, pixels_h;
    uint32_t *comp_pixels; // composited framebuffer (host + mapped children) for toplevel windows
    int comp_w, comp_h;
    X11Prop props[X11_MAX_PROPS];
    size_t prop_count;
} X11Window;

typedef struct {
    int used;
    uint32_t id;
    int client_idx;
    uint16_t w, h;
    uint8_t depth;
    uint32_t *pixels;
    uint32_t shm_seg;
    uint32_t shm_off;
} X11Pixmap;

typedef struct {
    int16_t x, y;
    uint16_t w, h;
} X11Rect;

typedef struct {
    int used;
    uint32_t id;
    int client_idx;
    uint32_t fg;
    uint32_t bg;
    int16_t clip_ox, clip_oy;
    X11Rect *clips;
    size_t clip_count;
    uint8_t has_clip;
} X11GC;

typedef struct {
    int used;
    uint32_t id;
    int client_idx;
    uint32_t drawable;
    uint32_t format;
    uint32_t fill_argb;
    int is_solid;
    int is_grad;
    int32_t g_x1, g_y1, g_x2, g_y2; // 16.16 fixed point
    uint32_t g_c0, g_c1;
    int repeat;
    int16_t clip_ox, clip_oy;
    X11Rect *clips;
    size_t clip_count;
    uint8_t has_clip;
} X11Picture;

typedef struct {
    uint32_t id;
    uint16_t w, h;
    int16_t x, y;
    int16_t x_off, y_off;
    uint32_t *pixels; // w * h premultiplied ARGB32 (for A8/A1: alpha in top byte)
} X11Glyph;

typedef struct {
    int used;
    uint32_t id;
    int client_idx;
    uint32_t format;
    X11Glyph *glyphs;
    size_t count, cap;
    uint16_t hash[1024]; // direct-mapped index + 1 for O(1) glyph lookup
} X11GlyphSet;

typedef struct {
    int used;
    uint32_t id;
    int client_idx;
    int64_t fd;
    const uint8_t *view;
    size_t size;
} X11ShmSeg;

typedef struct {
    int used;
    int64_t conn;
    int setup_done;
    uint16_t seq;
    uint32_t id_base;
    uint32_t id_mask;
    uint8_t *in_buf;
    size_t in_len, in_cap;
    uint8_t *out_buf;
    size_t out_len, out_cap;
    int64_t in_fds[X11_MAX_FDS];
    size_t in_fd_count;
    int dead;
} X11Client;

typedef struct {
    int used;
    int32_t id;
    char *create_json;
    char *ua_json;
    char *load_json;
    char *geom_json;
    char *reg_jsons[X11_MAX_WV_REGS];
    uint8_t reg_count;
    char *script_jsons[X11_MAX_WV_SCRIPTS];
    uint8_t script_count;
} X11WebViewState;

struct X11Server {
    HostDisplayHal hal;
    X11Io io;
    X11Options opt;
    int32_t screen_w, screen_h;
    int win_hi;
    uint32_t next_z;
    int any_dirty;
    X11Client clients[X11_MAX_CLIENTS];
    X11Window windows[X11_MAX_WINDOWS];
    X11Pixmap pixmaps[X11_MAX_PIXMAPS];
    X11GC gcs[X11_MAX_GCS];
    X11Picture picts[X11_MAX_PICTS];
    X11GlyphSet glyphsets[X11_MAX_GLYPHSETS];
    X11ShmSeg shms[X11_MAX_SHMS];
    struct { uint32_t atom; uint32_t owner; uint32_t time; } selections[16];
    // Direct-mapped O(1) lookup caches (slot + 1; 0 = empty; verified against used && id).
    uint16_t win_hash[4096];
    uint16_t pm_hash[4096];
    uint16_t gc_hash[2048];
    uint16_t pict_hash[4096];
    char *atoms[X11_MAX_ATOMS];
    uint32_t atom_count;
    uint32_t focus_win;
    uint32_t pointer_win;
    uint32_t grab_win; // explicit GrabPointer target (0 = none)
    uint32_t drag_win; // implicit X11 passive pointer grab while a mouse button is held
    double scroll_acc_x, scroll_acc_y; // sub-tick accumulator for macOS precise trackpad scrolling
    int16_t pointer_x, pointer_y;
    int16_t pointer_root_x, pointer_root_y;
    uint16_t key_mods;
    int webview_client; // client index registered via EXT_VMIA_WEBVIEW (-1 = none)
    char *wv_global_ua_json;
    X11WebViewState webviews[X11_MAX_WEBVIEWS];
    // Cached well-known atoms
    uint32_t a_wm_name, a_net_wm_name, a_utf8_string, a_string;
    uint32_t a_wm_protocols, a_wm_delete_window, a_net_supported;
    uint32_t a_net_active_window, a_clipboard, a_targets;
};

// ── Atom Table ───────────────────────────────────────────────────────────────

static const char *const kPredefinedAtoms[] = {
    NULL, // 0 = None
    "PRIMARY", "SECONDARY", "ARC", "ATOM", "BITMAP", "CARDINAL", "COLORMAP", "CURSOR",
    "CUT_BUFFER0", "CUT_BUFFER1", "CUT_BUFFER2", "CUT_BUFFER3", "CUT_BUFFER4", "CUT_BUFFER5",
    "CUT_BUFFER6", "CUT_BUFFER7", "DRAWABLE", "FONT", "INTEGER", "PIXMAP", "POINT", "RECTANGLE",
    "RESOURCE_MANAGER", "RGB_COLOR_MAP", "RGB_BEST_MAP", "RGB_BLUE_MAP", "RGB_DEFAULT_MAP",
    "RGB_GRAY_MAP", "RGB_GREEN_MAP", "RGB_RED_MAP", "STRING", "VISUALID", "WINDOW", "WM_COMMAND",
    "WM_HINTS", "WM_CLIENT_MACHINE", "WM_ICON_NAME", "WM_ICON_SIZE", "WM_NAME", "WM_NORMAL_HINTS",
    "WM_SIZE_HINTS", "WM_ZOOM_HINTS", "MIN_SPACE", "NORM_SPACE", "MAX_SPACE", "END_SPACE",
    "SUPERSCRIPT_X", "SUPERSCRIPT_Y", "SUBSCRIPT_X", "SUBSCRIPT_Y", "UNDERLINE_POSITION",
    "UNDERLINE_THICKNESS", "STRIKEOUT_ASCENT", "STRIKEOUT_DESCENT", "ITALIC_ANGLE", "X_HEIGHT",
    "QUAD_WIDTH", "WEIGHT", "POINT_SIZE", "RESOLUTION", "COPYRIGHT", "NOTICE", "FONT_NAME",
    "FAMILY_NAME", "FULL_NAME", "CAP_HEIGHT", "WM_CLASS", "WM_TRANSIENT_FOR"
};

static uint32_t intern_atom(X11Server *srv, const char *name, size_t len, int only_if_exists) {
    for (uint32_t i = 1; i < srv->atom_count; ++i) {
        if (srv->atoms[i] && strlen(srv->atoms[i]) == len && memcmp(srv->atoms[i], name, len) == 0)
            return i;
    }
    if (only_if_exists || srv->atom_count >= X11_MAX_ATOMS) return 0;
    char *copy = malloc(len + 1);
    if (!copy) return 0;
    memcpy(copy, name, len);
    copy[len] = '\0';
    uint32_t id = srv->atom_count++;
    srv->atoms[id] = copy;
    return id;
}

static uint32_t intern_cstr(X11Server *srv, const char *s) { return intern_atom(srv, s, strlen(s), 0); }

// ── Output Buffering ─────────────────────────────────────────────────────────

static int client_write(X11Client *c, const void *data, size_t len) {
    if (!c || c->dead || len == 0) return 0;
    if (c->out_len + len > c->out_cap) {
        size_t ncap = c->out_cap ? c->out_cap * 2 : 8192;
        while (ncap < c->out_len + len) ncap *= 2;
        uint8_t *nb = realloc(c->out_buf, ncap);
        if (!nb) { c->dead = 1; return -1; }
        c->out_buf = nb;
        c->out_cap = ncap;
    }
    memcpy(c->out_buf + c->out_len, data, len);
    c->out_len += len;
    return 0;
}

static void client_send_error(X11Client *c, uint8_t code, uint32_t bad_val, uint16_t minor_op, uint8_t major_op) {
    uint8_t err[32] = {0};
    err[0] = 0; // Error
    err[1] = code;
    wr16(err + 2, c->seq);
    wr32(err + 4, bad_val);
    wr16(err + 8, minor_op);
    err[10] = major_op;
    client_write(c, err, 32);
}

static void client_send_event(X11Client *c, const uint8_t ev[32]) {
    if (c && c->used && !c->dead && c->setup_done) client_write(c, ev, 32);
}

static uint32_t now_ms(X11Server *srv) {
    return srv->io.time_ms ? (uint32_t)srv->io.time_ms(srv->io.ctx) : 0;
}

// ── Resource Lookup ──────────────────────────────────────────────────────────

static X11Window *find_win(X11Server *srv, uint32_t id) {
    if (!id) return NULL;
    uint32_t h = (id ^ (id >> 12)) & 4095u;
    uint16_t hint = srv->win_hash[h];
    if (hint && srv->windows[hint - 1u].used && srv->windows[hint - 1u].id == id)
        return &srv->windows[hint - 1u];
    for (int i = 0; i < X11_MAX_WINDOWS; ++i)
        if (srv->windows[i].used && srv->windows[i].id == id) {
            srv->win_hash[h] = (uint16_t)(i + 1);
            return &srv->windows[i];
        }
    return NULL;
}

static X11Window *find_win_by_host_id(X11Server *srv, uint32_t host_win_id) {
    if (host_win_id & X11_WIN_ID_FLAG) {
        uint32_t idx = (host_win_id & ~X11_WIN_ID_FLAG) - 1u;
        if (idx < X11_MAX_WINDOWS && srv->windows[idx].used && srv->windows[idx].host_win_id == host_win_id)
            return &srv->windows[idx];
    }
    for (int i = 0; i < X11_MAX_WINDOWS; ++i)
        if (srv->windows[i].used && srv->windows[i].host_win_id == host_win_id) return &srv->windows[i];
    return NULL;
}

static X11Pixmap *find_pixmap(X11Server *srv, uint32_t id) {
    if (!id) return NULL;
    uint32_t h = (id ^ (id >> 12)) & 4095u;
    uint16_t hint = srv->pm_hash[h];
    if (hint && srv->pixmaps[hint - 1u].used && srv->pixmaps[hint - 1u].id == id)
        return &srv->pixmaps[hint - 1u];
    for (int i = 0; i < X11_MAX_PIXMAPS; ++i)
        if (srv->pixmaps[i].used && srv->pixmaps[i].id == id) {
            srv->pm_hash[h] = (uint16_t)(i + 1);
            return &srv->pixmaps[i];
        }
    return NULL;
}

static X11GC *find_gc(X11Server *srv, uint32_t id) {
    if (!id) return NULL;
    uint32_t h = (id ^ (id >> 11)) & 2047u;
    uint16_t hint = srv->gc_hash[h];
    if (hint && srv->gcs[hint - 1u].used && srv->gcs[hint - 1u].id == id)
        return &srv->gcs[hint - 1u];
    for (int i = 0; i < X11_MAX_GCS; ++i)
        if (srv->gcs[i].used && srv->gcs[i].id == id) {
            srv->gc_hash[h] = (uint16_t)(i + 1);
            return &srv->gcs[i];
        }
    return NULL;
}

static X11Picture *find_pict(X11Server *srv, uint32_t id) {
    if (!id) return NULL;
    uint32_t h = (id ^ (id >> 12)) & 4095u;
    uint16_t hint = srv->pict_hash[h];
    if (hint && srv->picts[hint - 1u].used && srv->picts[hint - 1u].id == id)
        return &srv->picts[hint - 1u];
    for (int i = 0; i < X11_MAX_PICTS; ++i)
        if (srv->picts[i].used && srv->picts[i].id == id) {
            srv->pict_hash[h] = (uint16_t)(i + 1);
            return &srv->picts[i];
        }
    return NULL;
}

static X11ShmSeg *find_shm(X11Server *srv, uint32_t id) {
    for (int i = 0; i < X11_MAX_SHMS; ++i)
        if (srv->shms[i].used && srv->shms[i].id == id) return &srv->shms[i];
    return NULL;
}

static uint32_t *ensure_win_pixels(X11Window *w) {
    if (!w || w->w == 0 || w->h == 0) return NULL;
    if (w->pixels && w->pixels_w == w->w && w->pixels_h == w->h) return w->pixels;
    uint32_t *nb = calloc((size_t)w->w * (size_t)w->h, sizeof(uint32_t));
    if (!nb) return NULL;
    if (w->bg_pixel) {
        uint32_t fill = w->bg_pixel | 0xff000000u;
        size_t total = (size_t)w->w * (size_t)w->h;
        for (size_t i = 0; i < total; ++i) nb[i] = fill;
    }
    if (w->pixels) {
        int cw = w->pixels_w < w->w ? w->pixels_w : w->w;
        int ch = w->pixels_h < w->h ? w->pixels_h : w->h;
        for (int y = 0; y < ch; ++y)
            memcpy(nb + (size_t)y * w->w, w->pixels + (size_t)y * w->pixels_w, (size_t)cw * 4);
        free(w->pixels);
    }
    w->pixels = nb;
    w->pixels_w = w->w;
    w->pixels_h = w->h;
    return nb;
}

// Find the top-level host window ancestor (plus offset from it) for any X11 window.
static X11Window *find_host_ancestor(X11Server *srv, X11Window *w, int *ox, int *oy) {
    int dx = 0, dy = 0;
    X11Window *cur = w;
    for (int guard = 0; guard < 32 && cur; ++guard) {
        if (cur->host_win_id) {
            if (ox) *ox = dx;
            if (oy) *oy = dy;
            return cur;
        }
        dx += cur->x;
        dy += cur->y;
        if (cur->parent_id == X11_ROOT_WIN || cur->parent_id == 0) break;
        cur = find_win(srv, cur->parent_id);
    }
    return NULL;
}

static void copy_row_u32(uint32_t *dst, const uint32_t *src, int count, int or_alpha);
static void blend_over_row_argb_u32(uint32_t *dst, const uint32_t *src, int count, uint32_t dst_or);

static void win_link_child(X11Server *srv, X11Window *w) {
    if (!w || !w->used) return;
    int16_t widx = (int16_t)(w - srv->windows);
    w->next_sibling = -1;
    X11Window *p = w->parent_id ? find_win(srv, w->parent_id) : NULL;
    if (!p) return;
    w->next_sibling = p->first_child;
    p->first_child = widx;
}

static void win_unlink_child(X11Server *srv, X11Window *w) {
    if (!w || !w->used || !w->parent_id) return;
    int16_t widx = (int16_t)(w - srv->windows);
    X11Window *p = find_win(srv, w->parent_id);
    if (!p) { w->next_sibling = -1; return; }
    int16_t *pp = &p->first_child;
    int guard = 0;
    while (*pp >= 0 && *pp < X11_MAX_WINDOWS && guard++ < X11_MAX_WINDOWS) {
        if (*pp == widx) {
            *pp = w->next_sibling;
            w->next_sibling = -1;
            return;
        }
        pp = &srv->windows[*pp].next_sibling;
    }
    w->next_sibling = -1;
}

static void composite_children_rect(X11Server *srv, X11Window *host, uint32_t *dst,
                                    const X11Window *parent, int px, int py,
                                    int cx0, int cy0, int cx1, int cy1, int depth) {
    if (!parent || parent->first_child < 0 || depth >= 16 || cx0 >= cx1 || cy0 >= cy1) return;
    X11Window *kids[256];
    int nkids = 0;
    int guard = 0;
    for (int16_t ci = parent->first_child; ci >= 0 && ci < X11_MAX_WINDOWS && guard++ < X11_MAX_WINDOWS;
         ci = srv->windows[ci].next_sibling) {
        X11Window *c = &srv->windows[ci];
        if (!c->used || !c->mapped || c->cls == 2 || c->gpu_res) continue;
        if (nkids < 256) kids[nkids++] = c;
    }
    for (int i = 1; i < nkids; ++i) {
        X11Window *key = kids[i];
        int j = i - 1;
        while (j >= 0 && kids[j]->z_order > key->z_order) {
            kids[j + 1] = kids[j];
            j--;
        }
        kids[j + 1] = key;
    }
    for (int i = 0; i < nkids; ++i) {
        X11Window *c = kids[i];
        int wx0 = px + c->x, wy0 = py + c->y;
        int wx1 = wx0 + c->w, wy1 = wy0 + c->h;
        int ix0 = wx0 > cx0 ? wx0 : cx0;
        int iy0 = wy0 > cy0 ? wy0 : cy0;
        int ix1 = wx1 < cx1 ? wx1 : cx1;
        int iy1 = wy1 < cy1 ? wy1 : cy1;
        if (ix0 >= ix1 || iy0 >= iy1) continue;
        if (c->pixels && c->pixels_w == c->w && c->pixels_h == c->h) {
            int cw = ix1 - ix0;
            for (int y = iy0; y < iy1; ++y) {
                const uint32_t *srow = c->pixels + (size_t)(y - wy0) * (size_t)c->w + (size_t)(ix0 - wx0);
                uint32_t *drow = dst + (size_t)y * (size_t)host->w + (size_t)ix0;
                if (c->depth == 32)
                    blend_over_row_argb_u32(drow, srow, cw, 0xff000000u);
                else
                    copy_row_u32(drow, srow, cw, 1);
            }
        }
        if (c->first_child >= 0)
            composite_children_rect(srv, host, dst, c, wx0, wy0, ix0, iy0, ix1, iy1, depth + 1);
    }
}

static int has_visible_sw_child(const X11Server *srv, const X11Window *parent, int depth) {
    if (!parent || parent->first_child < 0 || depth >= 16) return 0;
    int guard = 0;
    for (int16_t ci = parent->first_child; ci >= 0 && ci < X11_MAX_WINDOWS && guard++ < X11_MAX_WINDOWS;
         ci = srv->windows[ci].next_sibling) {
        const X11Window *c = &srv->windows[ci];
        if (!c->used || !c->mapped || c->cls == 2 || c->gpu_res) continue;
        if (c->pixels && c->pixels_w == c->w && c->pixels_h == c->h) return 1;
        if (c->first_child >= 0 && has_visible_sw_child(srv, c, depth + 1)) return 1;
    }
    return 0;
}

static uint32_t *ensure_comp_pixels(X11Window *host) {
    if (!host || host->w <= 0 || host->h <= 0) return NULL;
    if (host->comp_pixels && host->comp_w == host->w && host->comp_h == host->h) return host->comp_pixels;
    free(host->comp_pixels);
    host->comp_pixels = calloc((size_t)host->w * (size_t)host->h, 4);
    if (!host->comp_pixels) { host->comp_w = host->comp_h = 0; return NULL; }
    host->comp_w = host->w;
    host->comp_h = host->h;
    if (host->pixels && host->pixels_w == host->w && host->pixels_h == host->h)
        memcpy(host->comp_pixels, host->pixels, (size_t)host->w * (size_t)host->h * 4u);
    return host->comp_pixels;
}

static void present_window_rect(X11Server *srv, X11Window *w, int rx, int ry, int rw, int rh) {
    if (!w || (!srv->hal.win_present_argb && !srv->hal.win_present_argb_damage)) return;
    int ox = 0, oy = 0;
    X11Window *host = find_host_ancestor(srv, w, &ox, &oy);
    if (!host || !host->host_win_id || !host->mapped) return;
    if (!ensure_win_pixels(host)) return;
    int x0 = rx < 0 ? 0 : rx;
    int y0 = ry < 0 ? 0 : ry;
    int x1 = rx + rw > w->w ? w->w : rx + rw;
    int y1 = ry + rh > w->h ? w->h : ry + rh;
    if (x0 >= x1 || y0 >= y1) return;
    int hx0 = ox + x0, hy0 = oy + y0, hx1 = ox + x1, hy1 = oy + y1;
    if (hx0 < 0) hx0 = 0;
    if (hy0 < 0) hy0 = 0;
    if (hx1 > host->w) hx1 = host->w;
    if (hy1 > host->h) hy1 = host->h;
    if (hx0 >= hx1 || hy0 >= hy1) return;
    if (!host->dirty) {
        host->dirty = 1;
        srv->any_dirty++;
        host->dirty_x0 = hx0; host->dirty_y0 = hy0;
        host->dirty_x1 = hx1; host->dirty_y1 = hy1;
    } else {
        if (hx0 < host->dirty_x0) host->dirty_x0 = hx0;
        if (hy0 < host->dirty_y0) host->dirty_y0 = hy0;
        if (hx1 > host->dirty_x1) host->dirty_x1 = hx1;
        if (hy1 > host->dirty_y1) host->dirty_y1 = hy1;
    }
}

static void present_window(X11Server *srv, X11Window *w) {
    if (w) present_window_rect(srv, w, 0, 0, w->w, w->h);
}

static int flush_dirty_windows(X11Server *srv) {
    if (srv->any_dirty <= 0 || (!srv->hal.win_present_argb && !srv->hal.win_present_argb_damage)) return -1;
    uint32_t now = now_ms(srv);
    int wait_ms = -1;
    int limit = srv->win_hi < X11_MAX_WINDOWS ? srv->win_hi : X11_MAX_WINDOWS;
    for (int i = 0; i < limit; ++i) {
        X11Window *w = &srv->windows[i];
        if (!w->used || !w->dirty || !w->host_win_id || !w->mapped || !w->pixels) continue;
        uint32_t elapsed = now - w->last_present_ms;
        if (w->last_present_ms != 0 && elapsed < 16u) {
            int rem = (int)(16u - elapsed);
            if (wait_ms < 0 || rem < wait_ms) wait_ms = rem;
            continue;
        }
        int32_t dx = w->dirty_x0, dy = w->dirty_y0;
        int32_t dw = w->dirty_x1 - w->dirty_x0, dh = w->dirty_y1 - w->dirty_y0;
        w->dirty = 0;
        if (srv->any_dirty > 0) srv->any_dirty--;
        w->last_present_ms = now ? now : 1u;
        uint32_t *src_buf = w->pixels;
        if (w->first_child >= 0 && dw > 0 && dh > 0 && has_visible_sw_child(srv, w, 0)) {
            int comp_fresh = (!w->comp_pixels || w->comp_w != w->w || w->comp_h != w->h);
            uint32_t *comp = ensure_comp_pixels(w);
            if (comp) {
                if (comp_fresh) { dx = 0; dy = 0; dw = w->w; dh = w->h; }
                int x0 = dx < 0 ? 0 : dx, y0 = dy < 0 ? 0 : dy;
                int x1 = dx + dw > w->w ? w->w : dx + dw;
                int y1 = dy + dh > w->h ? w->h : dy + dh;
                if (x0 < x1 && y0 < y1) {
                    for (int y = y0; y < y1; ++y)
                        copy_row_u32(comp + (size_t)y * (size_t)w->w + (size_t)x0,
                                     w->pixels + (size_t)y * (size_t)w->w + (size_t)x0, x1 - x0, 0);
                    composite_children_rect(srv, w, comp, w, 0, 0, x0, y0, x1, y1, 0);
                }
                src_buf = comp;
            }
        }
        if (srv->hal.win_present_argb_damage && dw > 0 && dh > 0) {
            srv->hal.win_present_argb_damage(srv->hal.ctx, w->host_win_id, src_buf, w->w, w->h, w->w * 4, 1,
                                             w->depth == 32 ? 1 : 0, dx, dy, dw, dh);
        } else if (srv->hal.win_present_argb) {
            srv->hal.win_present_argb(srv->hal.ctx, w->host_win_id, src_buf, w->w, w->h, w->w * 4, 1,
                                      w->depth == 32 ? 1 : 0);
        }
    }
    return wait_ms;
}

static void free_window_slot(X11Server *srv, X11Window *w) {
    if (!w || !w->used) return;
    win_unlink_child(srv, w);
    // Detach any remaining children so their parent_id no longer points to a freed slot.
    int guard = 0;
    for (int16_t ci = w->first_child; ci >= 0 && ci < X11_MAX_WINDOWS && guard++ < X11_MAX_WINDOWS; ) {
        int16_t nxt = srv->windows[ci].next_sibling;
        srv->windows[ci].next_sibling = -1;
        srv->windows[ci].parent_id = 0;
        ci = nxt;
    }
    if (w->dirty && srv->any_dirty > 0) srv->any_dirty--;
    if (w->host_win_id && srv->hal.win_destroy) srv->hal.win_destroy(srv->hal.ctx, w->host_win_id);
    if (srv->focus_win == w->id) srv->focus_win = X11_ROOT_WIN;
    if (srv->pointer_win == w->id) srv->pointer_win = X11_ROOT_WIN;
    if (srv->grab_win == w->id) srv->grab_win = 0;
    if (srv->drag_win == w->id) srv->drag_win = 0;
    free(w->pixels);
    free(w->comp_pixels);
    for (size_t i = 0; i < w->prop_count; ++i) free(w->props[i].data);
    memset(w, 0, sizeof(*w));
}

static void destroy_window_tree(X11Server *srv, X11Window *w, int depth) {
    if (!w || !w->used || depth >= 16) return;
    int guard = 0;
    while (w->first_child >= 0 && w->first_child < X11_MAX_WINDOWS && guard++ < X11_MAX_WINDOWS) {
        X11Window *ch = &srv->windows[w->first_child];
        if (!ch->used) { w->first_child = -1; break; }
        destroy_window_tree(srv, ch, depth + 1);
    }
    free_window_slot(srv, w);
}

static void send_expose(X11Server *srv, X11Window *w) {
    if (!w || w->client_idx < 0 || w->client_idx >= X11_MAX_CLIENTS) return;
    X11Client *c = &srv->clients[w->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = 12; // Expose
    wr16(ev + 2, c->seq);
    wr32(ev + 4, w->id);
    wr16(ev + 8, 0);
    wr16(ev + 10, 0);
    wr16(ev + 12, w->w);
    wr16(ev + 14, w->h);
    wr16(ev + 16, 0);
    client_send_event(c, ev);
}

static void send_configure_notify(X11Server *srv, X11Window *w) {
    if (!w || w->client_idx < 0 || w->client_idx >= X11_MAX_CLIENTS) return;
    X11Client *c = &srv->clients[w->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = 22; // ConfigureNotify
    wr16(ev + 2, c->seq);
    wr32(ev + 4, w->id);
    wr32(ev + 8, w->id);
    wr32(ev + 12, 0); // above_sibling
    wr16(ev + 16, (uint16_t)w->x);
    wr16(ev + 18, (uint16_t)w->y);
    wr16(ev + 20, w->w);
    wr16(ev + 22, w->h);
    wr16(ev + 24, 0);
    ev[26] = (uint8_t)w->override_redirect;
    client_send_event(c, ev);
}

static void send_map_notify(X11Server *srv, X11Window *w) {
    if (!w || w->client_idx < 0 || w->client_idx >= X11_MAX_CLIENTS) return;
    X11Client *c = &srv->clients[w->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = 19; // MapNotify
    wr16(ev + 2, c->seq);
    wr32(ev + 4, w->id);
    wr32(ev + 8, w->id);
    ev[12] = (uint8_t)w->override_redirect;
    client_send_event(c, ev);
}

static void send_unmap_notify(X11Server *srv, X11Window *w) {
    if (!w || w->client_idx < 0 || w->client_idx >= X11_MAX_CLIENTS) return;
    X11Client *c = &srv->clients[w->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = 18; // UnmapNotify
    wr16(ev + 2, c->seq);
    wr32(ev + 4, w->id);
    wr32(ev + 8, w->id);
    client_send_event(c, ev);
}

static void update_window_title_from_prop(X11Server *srv, X11Window *w, uint32_t atom, const uint8_t *data, size_t len) {
    if (!w || !w->host_win_id || !srv->hal.win_set_title) return;
    if (atom != srv->a_wm_name && atom != srv->a_net_wm_name) return;
    char title[256];
    size_t n = len < sizeof(title) - 1 ? len : sizeof(title) - 1;
    memcpy(title, data, n);
    title[n] = '\0';
    srv->hal.win_set_title(srv->hal.ctx, w->host_win_id, title);
}

// ── Connection Setup ─────────────────────────────────────────────────────────

static void send_setup_reply(X11Server *srv, X11Client *c) {
    static const char vendor[] = "VMIA-X11";
    const size_t vendor_len = sizeof(vendor) - 1;
    const size_t vendor_pad = pad4(vendor_len);
    // 3 pixmap formats (depth 1, 24, 32): 3 * 8 = 24 bytes
    // 1 screen: 40 bytes + 2 depths (24: 8 + 24 = 32 bytes; 32: 8 + 24 = 32 bytes) = 104 bytes
    const size_t body_bytes = 32 + vendor_pad + 24 + 104;
    uint8_t buf[256];
    memset(buf, 0, sizeof(buf));
    uint8_t *p = buf;

    p[0] = 1; // Success
    wr16(p + 2, 11); // proto major
    wr16(p + 4, 0);  // proto minor
    wr16(p + 6, (uint16_t)(body_bytes / 4));
    p += 8;

    wr32(p + 0, 12000000);       // release_number
    wr32(p + 4, c->id_base);     // resource_id_base
    wr32(p + 8, c->id_mask);     // resource_id_mask
    wr32(p + 12, 256);           // motion_buffer_size
    wr16(p + 16, (uint16_t)vendor_len);
    wr16(p + 18, 0xffff);        // max_request_length
    p[20] = 1;                   // roots_len
    p[21] = 3;                   // pixmap_formats_len
    p[22] = 0;                   // image_byte_order (LSBFirst)
    p[23] = 0;                   // bitmap_format_bit_order (LeastSignificant)
    p[24] = 32;                  // scanline_unit
    p[25] = 32;                  // scanline_pad
    p[26] = 8;                   // min_keycode
    p[27] = 255;                 // max_keycode
    p += 32;

    memcpy(p, vendor, vendor_len);
    p += vendor_pad;

    // Pixmap formats (depth 1, 24, 32)
    p[0] = 1;  p[1] = 1;  p[2] = 32; p += 8;
    p[0] = 24; p[1] = 32; p[2] = 32; p += 8;
    p[0] = 32; p[1] = 32; p[2] = 32; p += 8;

    // Screen
    int32_t sw = srv->screen_w > 0 ? srv->screen_w : 1280;
    int32_t sh = srv->screen_h > 0 ? srv->screen_h : 800;
    wr32(p + 0, X11_ROOT_WIN);
    wr32(p + 4, X11_DEF_CMAP);
    wr32(p + 8, 0x00ffffffu);  // white_pixel
    wr32(p + 12, 0x00000000u); // black_pixel
    wr32(p + 16, 0);           // current_input_masks
    wr16(p + 20, (uint16_t)sw);
    wr16(p + 22, (uint16_t)sh);
    wr16(p + 24, (uint16_t)(sw * 254 / 960)); // width_in_millimeters (~96 DPI)
    wr16(p + 26, (uint16_t)(sh * 254 / 960));
    wr16(p + 28, 1);           // min_installed_maps
    wr16(p + 30, 1);           // max_installed_maps
    wr32(p + 32, X11_VIS_RGB24);
    p[36] = 0;                 // backing_stores (Never)
    p[37] = 0;                 // save_unders
    p[38] = 24;                // root_depth
    p[39] = 2;                 // allowed_depths_len (24 and 32)
    p += 40;

    // Depth 24 + Visual 0x21 (TrueColor)
    p[0] = 24; wr16(p + 2, 1); p += 8;
    wr32(p + 0, X11_VIS_RGB24);
    p[4] = 4; // TrueColor
    p[5] = 8; // bits_per_rgb_value
    wr16(p + 6, 256);
    wr32(p + 8, 0x00ff0000u);
    wr32(p + 12, 0x0000ff00u);
    wr32(p + 16, 0x000000ffu);
    p += 24;

    // Depth 32 + Visual 0x22 (TrueColor ARGB)
    p[0] = 32; wr16(p + 2, 1); p += 8;
    wr32(p + 0, X11_VIS_ARGB32);
    p[4] = 4; // TrueColor
    p[5] = 8;
    wr16(p + 6, 256);
    wr32(p + 8, 0x00ff0000u);
    wr32(p + 12, 0x0000ff00u);
    wr32(p + 16, 0x000000ffu);
    p += 24;

    client_write(c, buf, (size_t)(p - buf));
}

// ── Extension Handlers ───────────────────────────────────────────────────────

static void handle_bigreq(X11Client *c, const uint8_t *req) {
    if (req[1] == 0) { // BigReqEnable
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 8, 0x003fffffu); // max_request_length (~16 MiB)
        client_write(c, rep, 32);
    }
}

static void handle_ge(X11Client *c, const uint8_t *req) {
    if (req[1] == 0) { // GEQueryVersion
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr16(rep + 8, 1);
        wr16(rep + 10, 0);
        client_write(c, rep, 32);
    }
}

static void handle_sync(X11Client *c, const uint8_t *req) {
    if (req[1] == 0) { // Initialize
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        rep[8] = 3;
        rep[9] = 1;
        client_write(c, rep, 32);
    }
}

static void handle_xfixes(X11Client *c, const uint8_t *req) {
    if (req[1] == 0) { // QueryVersion
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 8, 5);
        wr32(rep + 12, 0);
        client_write(c, rep, 32);
    }
}

static void handle_randr(X11Server *srv, X11Client *c, const uint8_t *req) {
    uint8_t minor = req[1];
    int32_t sw = srv->screen_w > 0 ? srv->screen_w : 1280;
    int32_t sh = srv->screen_h > 0 ? srv->screen_h : 800;
    if (minor == 0) { // QueryVersion
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 8, 1);
        wr32(rep + 12, 5);
        client_write(c, rep, 32);
    } else if (minor == 8 || minor == 25) { // GetScreenResources / GetScreenResourcesCurrent
        // 1 CRTC (id=100), 1 Output (id=101), 1 Mode (id=102, name="default")
        const char *mname = "default";
        size_t mlen = strlen(mname);
        size_t extra = 4 + 4 + 32 + pad4(mlen);
        uint8_t rep[128] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, (uint32_t)(extra / 4));
        wr32(rep + 8, now_ms(srv));
        wr32(rep + 12, now_ms(srv));
        wr16(rep + 16, 1); // num_crtcs
        wr16(rep + 18, 1); // num_outputs
        wr16(rep + 20, 1); // num_modes
        wr16(rep + 22, (uint16_t)mlen);
        uint8_t *p = rep + 32;
        wr32(p, 100); p += 4; // crtc
        wr32(p, 101); p += 4; // output
        wr32(p + 0, 102);     // mode id
        wr16(p + 4, (uint16_t)sw);
        wr16(p + 6, (uint16_t)sh);
        wr32(p + 8, (uint32_t)(sw * sh * 60)); // dot_clock
        wr16(p + 16, (uint16_t)sw); // htotal
        wr16(p + 22, (uint16_t)sh); // vtotal
        wr16(p + 24, (uint16_t)mlen);
        p += 32;
        memcpy(p, mname, mlen);
        client_write(c, rep, 32 + extra);
    } else if (minor == 9) { // GetOutputInfo
        const char *oname = "VMIA-0";
        size_t olen = strlen(oname);
        size_t extra = 4 + 4 + pad4(olen);
        uint8_t rep[128] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, (uint32_t)(extra / 4));
        wr32(rep + 8, now_ms(srv));
        wr32(rep + 12, 100); // crtc
        wr32(rep + 16, (uint32_t)(sw * 254 / 960));
        wr32(rep + 20, (uint32_t)(sh * 254 / 960));
        rep[24] = 0; // Connected
        wr16(rep + 26, 1); // num_crtcs
        wr16(rep + 28, 1); // num_modes
        wr16(rep + 30, 1); // num_preferred
        // Wait: GetOutputInfo header is 36 bytes before lists? No, standard reply is 36 bytes (4 bytes extra in base)
        // Actually in RandR 1.2 GetOutputInfo: reply has 36 bytes fixed (24=conn, 25=subpixel, 26=num_crtcs, 28=num_modes, 30=num_preferred, 32=num_clones, 34=name_len)
        wr32(rep + 4, (uint32_t)((4 + extra) / 4));
        wr16(rep + 32, 0);
        wr16(rep + 34, (uint16_t)olen);
        uint8_t *p = rep + 36;
        wr32(p, 100); p += 4;
        wr32(p, 102); p += 4;
        memcpy(p, oname, olen);
        client_write(c, rep, 36 + extra);
    } else if (minor == 20) { // GetCrtcInfo
        uint8_t rep[40] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 2); // 1 output + 1 possible = 8 bytes
        wr32(rep + 8, now_ms(srv));
        wr16(rep + 16, (uint16_t)sw);
        wr16(rep + 18, (uint16_t)sh);
        wr32(rep + 20, 102); // mode
        wr16(rep + 24, 1);   // rotation normal
        wr16(rep + 26, 1);   // num_outputs
        wr16(rep + 28, 1);   // num_possible_outputs
        wr32(rep + 32, 101);
        wr32(rep + 36, 101);
        client_write(c, rep, 40);
    } else if (minor == 31) { // GetOutputPrimary
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 8, 101);
        client_write(c, rep, 32);
    } else if (minor == 42) { // GetMonitors
        uint8_t rep[60] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 7); // 28 bytes (24 monitor info + 4 output id)
        wr32(rep + 8, now_ms(srv));
        wr32(rep + 12, 1); // nMonitors
        wr32(rep + 16, 1); // nOutputs
        uint8_t *m = rep + 32;
        wr32(m + 0, intern_cstr(srv, "VMIA-0"));
        m[4] = 1; // primary
        m[5] = 1; // automatic
        wr16(m + 6, 1); // nOutput
        wr16(m + 12, (uint16_t)sw);
        wr16(m + 14, (uint16_t)sh);
        wr32(m + 16, (uint32_t)(sw * 254 / 960));
        wr32(m + 20, (uint32_t)(sh * 254 / 960));
        wr32(m + 24, 101);
        client_write(c, rep, 60);
    } else if (minor == 15 || minor == 10 || minor == 11) {
        // GetOutputProperty (15), ListOutputProperties (10), QueryOutputProperty (11) -> empty
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        client_write(c, rep, 32);
    } else if (minor == 6) { // GetScreenSizeRange
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr16(rep + 8, 64);
        wr16(rep + 10, 64);
        wr16(rep + 12, 8192);
        wr16(rep + 14, 8192);
        client_write(c, rep, 32);
    }
}

static X11GlyphSet *find_glyphset(X11Server *srv, uint32_t id) {
    if (!id) return NULL;
    for (int i = 0; i < X11_MAX_GLYPHSETS; ++i)
        if (srv->glyphsets[i].used && srv->glyphsets[i].id == id) return &srv->glyphsets[i];
    return NULL;
}

static void free_glyphset(X11GlyphSet *gs) {
    if (!gs || !gs->used) return;
    for (size_t i = 0; i < gs->count; ++i) free(gs->glyphs[i].pixels);
    free(gs->glyphs);
    memset(gs, 0, sizeof(*gs));
}

static X11Glyph *glyphset_find_glyph(X11GlyphSet *gs, uint32_t gid) {
    if (!gs || gs->count == 0) return NULL;
    uint32_t h = (gid ^ (gid >> 10)) & 1023u;
    uint16_t hint = gs->hash[h];
    if (hint && (size_t)(hint - 1u) < gs->count && gs->glyphs[hint - 1u].id == gid)
        return &gs->glyphs[hint - 1u];
    for (size_t i = 0; i < gs->count; ++i)
        if (gs->glyphs[i].id == gid) {
            gs->hash[h] = (uint16_t)(i + 1u);
            return &gs->glyphs[i];
        }
    return NULL;
}

static const uint8_t *shm_ensure_mapped(X11Server *srv, X11ShmSeg *s, size_t off, size_t nbytes) {
    if (!s || s->fd < 0 || !srv->io.map_fd) return NULL;
    size_t need = off + nbytes;
    if (!s->view || s->size < need) {
        if (s->view && srv->io.unmap_fd) srv->io.unmap_fd(srv->io.ctx, s->view, s->size);
        s->view = srv->io.map_fd(srv->io.ctx, s->fd, need);
        s->size = s->view ? need : 0;
    }
    if (!s->view) return NULL;
    if (srv->io.fetch_fd && nbytes > 0) srv->io.fetch_fd(srv->io.ctx, s->fd, off, nbytes);
    return s->view + off;
}

static void pixmap_sync_shm_rows(X11Server *srv, X11Pixmap *pm, int y0, int y1) {
    if (!pm || !pm->shm_seg) return;
    X11ShmSeg *s = find_shm(srv, pm->shm_seg);
    if (!s) return;
    if (!pm->pixels) {
        pm->pixels = calloc((size_t)pm->w * (size_t)pm->h, sizeof(uint32_t));
        if (!pm->pixels) return;
    }
    if (y0 < 0) y0 = 0;
    if (y1 > pm->h) y1 = pm->h;
    if (y0 >= y1) return;
    if (pm->depth == 8) {
        size_t stride = pad4((size_t)pm->w);
        size_t row_off = (size_t)y0 * stride;
        const uint8_t *src = shm_ensure_mapped(srv, s, pm->shm_off + row_off, stride * (size_t)(y1 - y0));
        if (!src) return;
        for (int y = y0; y < y1; ++y) {
            const uint8_t *sr = src + (size_t)(y - y0) * stride;
            uint32_t *dr = pm->pixels + (size_t)y * pm->w;
            for (int x = 0; x < pm->w; ++x) dr[x] = ((uint32_t)sr[x]) << 24;
        }
    } else if (pm->depth == 24 || pm->depth == 32) {
        size_t row_bytes = (size_t)pm->w * 4u;
        size_t row_off = (size_t)y0 * row_bytes;
        size_t nbytes = row_bytes * (size_t)(y1 - y0);
        const uint8_t *src = shm_ensure_mapped(srv, s, pm->shm_off + row_off, nbytes);
        if (!src) return;
        const uint32_t *sp = (const uint32_t *)src;
        uint32_t *dp = pm->pixels + (size_t)y0 * pm->w;
        size_t n = (size_t)(y1 - y0) * (size_t)pm->w;
        if (pm->depth == 32) {
            memcpy(dp, sp, nbytes);
        } else {
            for (size_t i = 0; i < n; ++i) dp[i] = sp[i] | 0xff000000u;
        }
    }
}

static void pixmap_sync_shm_in(X11Server *srv, X11Pixmap *pm) {
    if (pm) pixmap_sync_shm_rows(srv, pm, 0, pm->h);
}

static inline uint32_t div255(uint32_t x) {
    uint32_t t = x + 128u;
    return (t + (t >> 8)) >> 8;
}

static inline uint32_t mul_argb_a8(uint32_t c, uint32_t a) {
    if (a == 255) return c;
    if (a == 0) return 0;
    uint32_t ca = div255((c >> 24) * a);
    uint32_t cr = div255(((c >> 16) & 0xffu) * a);
    uint32_t cg = div255(((c >> 8) & 0xffu) * a);
    uint32_t cb = div255((c & 0xffu) * a);
    return (ca << 24) | (cr << 16) | (cg << 8) | cb;
}

static inline uint32_t blend_pixel(uint8_t op, uint32_t src, uint32_t dst) {
    if (op == 0) return 0; // Clear
    if (op == 1) return src; // Src
    if (op == 12) { // Add
        uint32_t oa = (src >> 24) + (dst >> 24); if (oa > 255u) oa = 255u;
        uint32_t or_ = ((src >> 16) & 0xffu) + ((dst >> 16) & 0xffu); if (or_ > 255u) or_ = 255u;
        uint32_t og = ((src >> 8) & 0xffu) + ((dst >> 8) & 0xffu); if (og > 255u) og = 255u;
        uint32_t ob = (src & 0xffu) + (dst & 0xffu); if (ob > 255u) ob = 255u;
        return (oa << 24) | (or_ << 16) | (og << 8) | ob;
    }
    if (op == 13) { // Saturate (disjoint coverage accumulation)
        uint32_t sa = src >> 24, da = dst >> 24;
        if (sa == 0 || da == 255u) return dst;
        uint32_t inv_da = 255u - da;
        uint32_t f = sa <= inv_da ? 255u : (inv_da * 255u + sa / 2u) / sa;
        uint32_t oa = da + div255(sa * f); if (oa > 255u) oa = 255u;
        uint32_t or_ = ((dst >> 16) & 0xffu) + div255(((src >> 16) & 0xffu) * f); if (or_ > 255u) or_ = 255u;
        uint32_t og = ((dst >> 8) & 0xffu) + div255(((src >> 8) & 0xffu) * f); if (og > 255u) og = 255u;
        uint32_t ob = (dst & 0xffu) + div255((src & 0xffu) * f); if (ob > 255u) ob = 255u;
        return (oa << 24) | (or_ << 16) | (og << 8) | ob;
    }
    // Default: Over (op == 3)
    uint32_t sa = src >> 24;
    if (sa == 255) return src;
    if (sa == 0) return dst;
    uint32_t inv = 255u - sa;
    uint32_t da = div255((dst >> 24) * inv);
    uint32_t dr = div255(((dst >> 16) & 0xffu) * inv);
    uint32_t dg = div255(((dst >> 8) & 0xffu) * inv);
    uint32_t db = div255((dst & 0xffu) * inv);
    uint32_t oa = sa + da; if (oa > 255u) oa = 255u;
    uint32_t or_ = ((src >> 16) & 0xffu) + dr; if (or_ > 255u) or_ = 255u;
    uint32_t og = ((src >> 8) & 0xffu) + dg; if (og > 255u) og = 255u;
    uint32_t ob = (src & 0xffu) + db; if (ob > 255u) ob = 255u;
    return (oa << 24) | (or_ << 16) | (og << 8) | ob;
}

static void copy_row_u32(uint32_t *dst, const uint32_t *src, int count, int or_alpha) {
    if (count <= 0) return;
    if (!or_alpha) {
        memmove(dst, src, (size_t)count * 4u);
        return;
    }
    int i = 0;
#ifdef __wasm_simd128__
    v128_t v_ff = wasm_i32x4_splat((int32_t)0xff000000u);
    for (; i + 4 <= count; i += 4)
        wasm_v128_store(dst + i, wasm_v128_or(wasm_v128_load(src + i), v_ff));
#endif
    for (; i < count; ++i) dst[i] = src[i] | 0xff000000u;
}

static void fill_row_u32(uint32_t *dst, int count, uint32_t val) {
    int i = 0;
#ifdef __wasm_simd128__
    v128_t vv = wasm_i32x4_splat((int32_t)val);
    for (; i + 4 <= count; i += 4) wasm_v128_store(dst + i, vv);
#endif
    for (; i < count; ++i) dst[i] = val;
}

static void blend_over_row_solid_u32(uint32_t *dst, int count, uint32_t src, uint32_t dst_or) {
    uint32_t sa = src >> 24;
    if (sa == 255) { fill_row_u32(dst, count, src | dst_or); return; }
    if (sa == 0) return;
    int i = 0;
#ifdef __wasm_simd128__
    uint16_t inv = (uint16_t)(255u - sa);
    v128_t v_inv = wasm_i16x8_splat((int16_t)inv);
    v128_t v_128 = wasm_i16x8_splat(128);
    v128_t v_src = wasm_i32x4_splat((int32_t)src);
    v128_t v_or  = wasm_i32x4_splat((int32_t)dst_or);
    for (; i + 4 <= count; i += 4) {
        v128_t d = wasm_v128_load(dst + i);
        v128_t d_lo = wasm_u16x8_extend_low_u8x16(d);
        v128_t d_hi = wasm_u16x8_extend_high_u8x16(d);
        v128_t p_lo = wasm_i16x8_add(wasm_i16x8_mul(d_lo, v_inv), v_128);
        v128_t p_hi = wasm_i16x8_add(wasm_i16x8_mul(d_hi, v_inv), v_128);
        p_lo = wasm_u16x8_shr(wasm_i16x8_add(p_lo, wasm_u16x8_shr(p_lo, 8)), 8);
        p_hi = wasm_u16x8_shr(wasm_i16x8_add(p_hi, wasm_u16x8_shr(p_hi, 8)), 8);
        v128_t scaled = wasm_u8x16_narrow_i16x8(p_lo, p_hi);
        v128_t out = wasm_v128_or(wasm_u8x16_add_sat(v_src, scaled), v_or);
        wasm_v128_store(dst + i, out);
    }
#endif
    for (; i < count; ++i) dst[i] = blend_pixel(3, src, dst[i]) | dst_or;
}

// Fast Porter-Duff Over: solid premultiplied ARGB `src` modulated by `mask_argb[i] >> 24` over `dst[i]`.
static void blend_over_row_argb_u32(uint32_t *dst, const uint32_t *src, int count, uint32_t dst_or) {
    int i = 0;
#ifdef __wasm_simd128__
    v128_t v_255 = wasm_i16x8_splat(255);
    v128_t v_128 = wasm_i16x8_splat(128);
    v128_t v_or  = wasm_i32x4_splat((int32_t)dst_or);
    v128_t v_amask = wasm_i32x4_splat((int32_t)0xff000000u);
    for (; i + 4 <= count; i += 4) {
        v128_t s = wasm_v128_load(src + i);
        v128_t a_only = wasm_v128_and(s, v_amask);
        if (!wasm_v128_any_true(a_only)) continue; // all 4 pixels fully transparent
        if (wasm_i32x4_all_true(wasm_i32x4_eq(a_only, v_amask))) {
            wasm_v128_store(dst + i, wasm_v128_or(s, v_or)); // all 4 pixels fully opaque
            continue;
        }
        v128_t sa_b = wasm_i8x16_shuffle(s, s, 3,3,3,3, 7,7,7,7, 11,11,11,11, 15,15,15,15);
        v128_t inv_lo = wasm_i16x8_sub(v_255, wasm_u16x8_extend_low_u8x16(sa_b));
        v128_t inv_hi = wasm_i16x8_sub(v_255, wasm_u16x8_extend_high_u8x16(sa_b));
        v128_t d = wasm_v128_load(dst + i);
        v128_t lo = wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(d), inv_lo), v_128);
        v128_t hi = wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(d), inv_hi), v_128);
        lo = wasm_u16x8_shr(wasm_i16x8_add(lo, wasm_u16x8_shr(lo, 8)), 8);
        hi = wasm_u16x8_shr(wasm_i16x8_add(hi, wasm_u16x8_shr(hi, 8)), 8);
        v128_t out = wasm_v128_or(wasm_u8x16_add_sat(s, wasm_u8x16_narrow_i16x8(lo, hi)), v_or);
        wasm_v128_store(dst + i, out);
    }
#endif
    for (; i < count; ++i) {
        uint32_t sc = src[i];
        uint32_t sa = sc >> 24;
        if (sa == 0) continue;
        if (sa == 255u) { dst[i] = sc | dst_or; continue; }
        dst[i] = blend_pixel(3, sc, dst[i]) | dst_or;
    }
}

static void blend_over_row_solid_mask_a8(uint32_t *dst, const uint32_t *mask, int count,
                                         uint32_t src, uint32_t dst_or) {
    if ((src >> 24) == 0) return;
    int i = 0;
#ifdef __wasm_simd128__
    v128_t v_src_lo = wasm_u16x8_extend_low_u8x16(wasm_i32x4_splat((int32_t)src));
    v128_t v_128 = wasm_i16x8_splat(128);
    v128_t v_255 = wasm_i16x8_splat(255);
    v128_t v_or  = wasm_i32x4_splat((int32_t)dst_or);
    for (; i + 4 <= count; i += 4) {
        v128_t m = wasm_v128_load(mask + i);
        // Quick skip when all 4 mask alphas are zero (common in glyph/icon whitespace)
        if (!wasm_v128_any_true(wasm_v128_and(m, wasm_i32x4_splat((int32_t)0xff000000u)))) continue;
        // Replicate each pixel's alpha byte (byte 3, 7, 11, 15) across its 4 channels
        v128_t ma_b = wasm_i8x16_shuffle(m, m, 3,3,3,3, 7,7,7,7, 11,11,11,11, 15,15,15,15);
        v128_t ma_lo = wasm_u16x8_extend_low_u8x16(ma_b);
        v128_t ma_hi = wasm_u16x8_extend_high_u8x16(ma_b);
        // sc = div255(src * ma)
        v128_t s_lo = wasm_i16x8_add(wasm_i16x8_mul(v_src_lo, ma_lo), v_128);
        v128_t s_hi = wasm_i16x8_add(wasm_i16x8_mul(v_src_lo, ma_hi), v_128);
        s_lo = wasm_u16x8_shr(wasm_i16x8_add(s_lo, wasm_u16x8_shr(s_lo, 8)), 8);
        s_hi = wasm_u16x8_shr(wasm_i16x8_add(s_hi, wasm_u16x8_shr(s_hi, 8)), 8);
        v128_t sc_b = wasm_u8x16_narrow_i16x8(s_lo, s_hi);
        // inv = 255 - sc_alpha
        v128_t sa_b = wasm_i8x16_shuffle(sc_b, sc_b, 3,3,3,3, 7,7,7,7, 11,11,11,11, 15,15,15,15);
        v128_t inv_lo = wasm_i16x8_sub(v_255, wasm_u16x8_extend_low_u8x16(sa_b));
        v128_t inv_hi = wasm_i16x8_sub(v_255, wasm_u16x8_extend_high_u8x16(sa_b));
        v128_t d = wasm_v128_load(dst + i);
        v128_t d_lo = wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_low_u8x16(d), inv_lo), v_128);
        v128_t d_hi = wasm_i16x8_add(wasm_i16x8_mul(wasm_u16x8_extend_high_u8x16(d), inv_hi), v_128);
        d_lo = wasm_u16x8_shr(wasm_i16x8_add(d_lo, wasm_u16x8_shr(d_lo, 8)), 8);
        d_hi = wasm_u16x8_shr(wasm_i16x8_add(d_hi, wasm_u16x8_shr(d_hi, 8)), 8);
        v128_t out = wasm_v128_or(wasm_u8x16_add_sat(sc_b, wasm_u8x16_narrow_i16x8(d_lo, d_hi)), v_or);
        wasm_v128_store(dst + i, out);
    }
#endif
    for (; i < count; ++i) {
        uint32_t ma = mask[i] >> 24;
        if (!ma) continue;
        uint32_t sc = mul_argb_a8(src, ma);
        dst[i] = blend_pixel(3, sc, dst[i]) | dst_or;
    }
}

static inline int gc_in_clip(const X11GC *gc, int x, int y) {
    if (!gc || !gc->has_clip) return 1;
    if (gc->clip_count == 0) return 0;
    for (size_t i = 0; i < gc->clip_count; ++i) {
        int rx = gc->clip_ox + gc->clips[i].x;
        int ry = gc->clip_oy + gc->clips[i].y;
        if (x >= rx && x < rx + gc->clips[i].w && y >= ry && y < ry + gc->clips[i].h) return 1;
    }
    return 0;
}

static inline int pict_in_clip(const X11Picture *dp, int x, int y) {
    if (!dp->has_clip) return 1;
    if (dp->clip_count == 0) return 0;
    for (size_t i = 0; i < dp->clip_count; ++i) {
        int rx = dp->clip_ox + dp->clips[i].x;
        int ry = dp->clip_oy + dp->clips[i].y;
        if (x >= rx && x < rx + dp->clips[i].w && y >= ry && y < ry + dp->clips[i].h) return 1;
    }
    return 0;
}

static void parse_pict_attrs(X11Picture *pt, uint32_t vmask, const uint8_t *vals, size_t vlen) {
    size_t pos = 0;
    for (int bit = 0; bit < 14; ++bit) {
        if (!(vmask & (1u << bit))) continue;
        if (pos + 4 > vlen) break;
        uint32_t v = rd32(vals + pos);
        pos += 4;
        if (bit == 0) pt->repeat = (int)v;
        else if (bit == 2) pt->clip_ox = (int16_t)v;
        else if (bit == 3) pt->clip_oy = (int16_t)v;
        else if (bit == 6 && v == 0) { // CPClipMask = None: clear clip rectangles!
            free(pt->clips);
            pt->clips = NULL;
            pt->clip_count = 0;
            pt->has_clip = 0;
        }
    }
}

static inline uint32_t sample_picture(const X11Picture *sp, const uint32_t *pix, int sw, int sh, int sx, int sy) {
    if (sp->is_solid) return sp->fill_argb;
    if (sp->is_grad) {
        int64_t dx = (int64_t)sp->g_x2 - sp->g_x1;
        int64_t dy = (int64_t)sp->g_y2 - sp->g_y1;
        int64_t denom = (dx * dx + dy * dy) >> 16;
        int64_t t = 0;
        if (denom > 0) {
            int64_t px = ((int64_t)sx << 16) - sp->g_x1;
            int64_t py = ((int64_t)sy << 16) - sp->g_y1;
            t = ((px * dx + py * dy) >> 8) / denom; // 0..256
            if (t < 0) t = 0; else if (t > 256) t = 256;
        }
        uint32_t c0 = sp->g_c0, c1 = sp->g_c1, inv = (uint32_t)(256 - t), ft = (uint32_t)t;
        uint32_t a = (((c0 >> 24) * inv + (c1 >> 24) * ft) >> 8) & 0xffu;
        uint32_t r = ((((c0 >> 16) & 0xffu) * inv + ((c1 >> 16) & 0xffu) * ft) >> 8) & 0xffu;
        uint32_t g = ((((c0 >> 8) & 0xffu) * inv + ((c1 >> 8) & 0xffu) * ft) >> 8) & 0xffu;
        uint32_t b = (((c0 & 0xffu) * inv + (c1 & 0xffu) * ft) >> 8) & 0xffu;
        return (a << 24) | (r << 16) | (g << 8) | b;
    }
    if (!pix || sw <= 0 || sh <= 0) return 0;
    if (sp->repeat == 1) { // RepeatNormal
        sx = ((sx % sw) + sw) % sw;
        sy = ((sy % sh) + sh) % sh;
    } else if (sp->repeat == 2) { // RepeatPad
        if (sx < 0) sx = 0; else if (sx >= sw) sx = sw - 1;
        if (sy < 0) sy = 0; else if (sy >= sh) sy = sh - 1;
    } else if (sx < 0 || sx >= sw || sy < 0 || sy >= sh) {
        return 0;
    }
    uint32_t c = pix[(size_t)sy * sw + sx];
    if (sp->format == X11_PICT_FMT_RGB24) c |= 0xff000000u;
    return c;
}

static void handle_render(X11Server *srv, X11Client *c, int cidx, const uint8_t *req, size_t len) {
    uint8_t minor = req[1];
    if (minor == 0) { // QueryVersion
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 8, 0);
        wr32(rep + 12, 11);
        client_write(c, rep, 32);
    } else if (minor == 1) { // QueryPictFormats
        // 4 formats (4 * 28 = 112 bytes), 1 screen (8 bytes) + 2 depths (2 * 8 = 16) + 2 visuals (2 * 8 = 16) = 40 bytes
        // Total extra = 152 bytes = 38 words
        uint8_t rep[32 + 152];
        memset(rep, 0, sizeof(rep));
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 152 / 4);
        wr32(rep + 8, 4);  // num_formats
        wr32(rep + 12, 1); // num_screens
        wr32(rep + 16, 2); // num_depths
        wr32(rep + 20, 2); // num_visuals
        wr32(rep + 24, 0); // num_subpixel
        uint8_t *p = rep + 32;
        // Format 1: A1
        wr32(p + 0, X11_PICT_FMT_A1); p[4] = 1; p[5] = 1; wr16(p + 20, 0); wr16(p + 22, 1); p += 28;
        // Format 2: A8
        wr32(p + 0, X11_PICT_FMT_A8); p[4] = 1; p[5] = 8; wr16(p + 20, 0); wr16(p + 22, 0xff); p += 28;
        // Format 3: RGB24
        wr32(p + 0, X11_PICT_FMT_RGB24); p[4] = 1; p[5] = 24;
        wr16(p + 8, 16); wr16(p + 10, 0xff); wr16(p + 12, 8); wr16(p + 14, 0xff);
        wr16(p + 16, 0); wr16(p + 18, 0xff); p += 28;
        // Format 4: ARGB32
        wr32(p + 0, X11_PICT_FMT_ARGB32); p[4] = 1; p[5] = 32;
        wr16(p + 8, 16); wr16(p + 10, 0xff); wr16(p + 12, 8); wr16(p + 14, 0xff);
        wr16(p + 16, 0); wr16(p + 18, 0xff); wr16(p + 20, 24); wr16(p + 22, 0xff); p += 28;
        // Screen
        wr32(p + 0, 2); wr32(p + 4, X11_PICT_FMT_RGB24); p += 8;
        // Depth 24
        p[0] = 24; wr16(p + 2, 1); p += 8;
        wr32(p + 0, X11_VIS_RGB24); wr32(p + 4, X11_PICT_FMT_RGB24); p += 8;
        // Depth 32
        p[0] = 32; wr16(p + 2, 1); p += 8;
        wr32(p + 0, X11_VIS_ARGB32); wr32(p + 4, X11_PICT_FMT_ARGB32);
        client_write(c, rep, sizeof(rep));
    } else if (minor == 2) { // QueryPictIndexValues
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        client_write(c, rep, 32);
    } else if (minor == 4 && len >= 20) { // CreatePicture
        uint32_t pid = rd32(req + 4), drw = rd32(req + 8), fmt = rd32(req + 12), vmask = rd32(req + 16);
        for (int i = 0; i < X11_MAX_PICTS; ++i) {
            if (!srv->picts[i].used) {
                srv->picts[i] = (X11Picture){.used = 1, .id = pid, .client_idx = cidx, .drawable = drw, .format = fmt};
                parse_pict_attrs(&srv->picts[i], vmask, req + 20, len - 20);
                break;
            }
        }
    } else if (minor == 5 && len >= 12) { // ChangePicture
        X11Picture *pt = find_pict(srv, rd32(req + 4));
        if (pt) parse_pict_attrs(pt, rd32(req + 8), req + 12, len - 12);
    } else if (minor == 6 && len >= 12) { // SetPictureClipRectangles
        X11Picture *pt = find_pict(srv, rd32(req + 4));
        if (pt) {
            pt->clip_ox = rds16(req + 8);
            pt->clip_oy = rds16(req + 10);
            size_t n = (len - 12) / 8;
            free(pt->clips);
            pt->clips = NULL;
            pt->clip_count = 0;
            pt->has_clip = 1; // n == 0 means empty clip region (clip everything), NOT no clip!
            if (n > 0) {
                pt->clips = malloc(n * sizeof(X11Rect));
                if (pt->clips) {
                    pt->clip_count = n;
                    for (size_t i = 0; i < n; ++i) {
                        pt->clips[i].x = rds16(req + 12 + i * 8);
                        pt->clips[i].y = rds16(req + 12 + i * 8 + 2);
                        pt->clips[i].w = rd16(req + 12 + i * 8 + 4);
                        pt->clips[i].h = rd16(req + 12 + i * 8 + 6);
                    }
                }
            }
        }
    } else if (minor == 7 && len >= 8) { // FreePicture
        X11Picture *pt = find_pict(srv, rd32(req + 4));
        if (pt) {
            free(pt->clips);
            memset(pt, 0, sizeof(*pt));
        }
    } else if (minor == 8 && len >= 36) { // Composite
        uint8_t op = req[4];
        X11Picture *sp = find_pict(srv, rd32(req + 8));
        X11Picture *mp = find_pict(srv, rd32(req + 12));
        X11Picture *dp = find_pict(srv, rd32(req + 16));
        int16_t sx = rds16(req + 20), sy = rds16(req + 22);
        int16_t mx = rds16(req + 24), my = rds16(req + 26);
        int16_t dx = rds16(req + 28), dy = rds16(req + 30);
        uint16_t w = rd16(req + 32), h = rd16(req + 34);
        if (!sp || !dp) return;
        if (dp->has_clip && dp->clip_count == 0) return;
        X11Window *dw = find_win(srv, dp->drawable);
        X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, dp->drawable);
        if (dpm) pixmap_sync_shm_rows(srv, dpm, dy, dy + h);
        uint32_t *dst_pix = dw ? ensure_win_pixels(dw) : (dpm ? dpm->pixels : NULL);
        int dst_w = dw ? dw->w : (dpm ? dpm->w : 0);
        int dst_h = dw ? dw->h : (dpm ? dpm->h : 0);
        if (!dst_pix || dst_w <= 0 || dst_h <= 0) return;
        const uint32_t *src_pix = NULL; int src_w = 0, src_h = 0;
        if (!sp->is_solid) {
            X11Window *sw = find_win(srv, sp->drawable);
            X11Pixmap *spm = sw ? NULL : find_pixmap(srv, sp->drawable);
            if (spm) {
                if (sp->repeat) pixmap_sync_shm_in(srv, spm);
                else pixmap_sync_shm_rows(srv, spm, sy, sy + h);
            }
            src_pix = sw ? sw->pixels : (spm ? spm->pixels : NULL);
            src_w = sw ? sw->w : (spm ? spm->w : 0);
            src_h = sw ? sw->h : (spm ? spm->h : 0);
        }
        const uint32_t *msk_pix = NULL; int msk_w = 0, msk_h = 0;
        if (mp && !mp->is_solid) {
            X11Window *mw = find_win(srv, mp->drawable);
            X11Pixmap *mpm = mw ? NULL : find_pixmap(srv, mp->drawable);
            if (mpm) {
                if (mp->repeat) pixmap_sync_shm_in(srv, mpm);
                else pixmap_sync_shm_rows(srv, mpm, my, my + h);
            }
            msk_pix = mw ? mw->pixels : (mpm ? mpm->pixels : NULL);
            msk_w = mw ? mw->w : (mpm ? mpm->w : 0);
            msk_h = mw ? mw->h : (mpm ? mpm->h : 0);
        }
        uint32_t dst_or = (dp->format == X11_PICT_FMT_RGB24) ? 0xff000000u : 0u;
        int x0 = dx < 0 ? -dx : 0, y0 = dy < 0 ? -dy : 0;
        int x1 = dx + w > dst_w ? dst_w - dx : w;
        int y1 = dy + h > dst_h ? dst_h - dy : h;
        if (x0 < x1 && y0 < y1) {
            if (!dp->has_clip && !mp && sp->is_solid && (op == 0 || op == 1 || op == 3)) {
                uint32_t sc = sp->fill_argb;
                int span = x1 - x0;
                for (int y = y0; y < y1; ++y) {
                    uint32_t *row = dst_pix + (size_t)(dy + y) * dst_w + (dx + x0);
                    if (op == 0) fill_row_u32(row, span, dst_or);
                    else if (op == 1) fill_row_u32(row, span, sc | dst_or);
                    else blend_over_row_solid_u32(row, span, sc, dst_or);
                }
            } else if (!dp->has_clip && !mp && !sp->is_solid && !sp->is_grad && src_pix && !sp->repeat &&
                       (op == 1 || (op == 3 && sp->format == X11_PICT_FMT_RGB24)) &&
                       sx + x0 >= 0 && sx + x1 <= src_w && sy + y0 >= 0 && sy + y1 <= src_h) {
                int span = x1 - x0;
                for (int y = y0; y < y1; ++y) {
                    const uint32_t *srow = src_pix + (size_t)(sy + y) * src_w + (sx + x0);
                    uint32_t *drow = dst_pix + (size_t)(dy + y) * dst_w + (dx + x0);
                    if (dst_or == 0 && sp->format != X11_PICT_FMT_RGB24) {
                        memcpy(drow, srow, (size_t)span * 4u);
                    } else {
                        copy_row_u32(drow, srow, span, 1);
                    }
                }
            } else if (!dp->has_clip && !mp && !sp->is_solid && !sp->is_grad && src_pix && !sp->repeat &&
                       op == 3 && sp->format != X11_PICT_FMT_RGB24 &&
                       sx + x0 >= 0 && sx + x1 <= src_w && sy + y0 >= 0 && sy + y1 <= src_h) {
                int span = x1 - x0;
                for (int y = y0; y < y1; ++y) {
                    const uint32_t *srow = src_pix + (size_t)(sy + y) * src_w + (sx + x0);
                    uint32_t *drow = dst_pix + (size_t)(dy + y) * dst_w + (dx + x0);
                    blend_over_row_argb_u32(drow, srow, span, dst_or);
                }
            } else if (!dp->has_clip && mp && !mp->is_solid && !mp->is_grad && !mp->repeat && msk_pix &&
                       sp->is_solid && op == 3 &&
                       mx + x0 >= 0 && mx + x1 <= msk_w && my + y0 >= 0 && my + y1 <= msk_h) {
                int span = x1 - x0;
                for (int y = y0; y < y1; ++y) {
                    const uint32_t *mrow = msk_pix + (size_t)(my + y) * msk_w + (mx + x0);
                    uint32_t *drow = dst_pix + (size_t)(dy + y) * dst_w + (dx + x0);
                    blend_over_row_solid_mask_a8(drow, mrow, span, sp->fill_argb, dst_or);
                }
            } else {
                for (int y = y0; y < y1; ++y) {
                    int ty = dy + y;
                    for (int x = x0; x < x1; ++x) {
                        int tx = dx + x;
                        if (dp->has_clip && !pict_in_clip(dp, tx, ty)) continue;
                        uint32_t sc = sample_picture(sp, src_pix, src_w, src_h, sx + x, sy + y);
                        if (mp) {
                            uint32_t mc = sample_picture(mp, msk_pix, msk_w, msk_h, mx + x, my + y);
                            sc = mul_argb_a8(sc, mc >> 24);
                        }
                        dst_pix[(size_t)ty * dst_w + tx] = blend_pixel(op, sc, dst_pix[(size_t)ty * dst_w + tx]) | dst_or;
                    }
                }
            }
        }
        if (dw) present_window_rect(srv, dw, dx, dy, w, h);
    } else if (minor == 10 && len >= 24) { // Trapezoids (Cairo rounded rects, buttons, masks, paths)
        uint8_t op = req[4];
        X11Picture *sp = find_pict(srv, rd32(req + 8));
        X11Picture *dp = find_pict(srv, rd32(req + 12));
        int16_t src_x = rds16(req + 20), src_y = rds16(req + 22);
        if (!sp || !dp) return;
        if (dp->has_clip && dp->clip_count == 0) return;
        X11Window *dw = find_win(srv, dp->drawable);
        X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, dp->drawable);
        if (dpm) {
            int min_y = dpm->h, max_y = 0;
            for (size_t t = 24; t + 40 <= len; t += 40) {
                int y0 = ((int32_t)rd32(req + t + 0)) >> 16;
                int y1 = (((int32_t)rd32(req + t + 4)) + 65535) >> 16;
                if (y0 < min_y) min_y = y0;
                if (y1 > max_y) max_y = y1;
            }
            if (min_y < max_y) pixmap_sync_shm_rows(srv, dpm, min_y, max_y);
        }
        uint32_t *dst_pix = dw ? ensure_win_pixels(dw) : (dpm ? dpm->pixels : NULL);
        int dst_w = dw ? dw->w : (dpm ? dpm->w : 0);
        int dst_h = dw ? dw->h : (dpm ? dpm->h : 0);
        if (!dst_pix || dst_w <= 0 || dst_h <= 0) return;
        const uint32_t *src_pix = NULL; int src_w = 0, src_h = 0;
        if (!sp->is_solid) {
            X11Window *sw = find_win(srv, sp->drawable);
            X11Pixmap *spm = sw ? NULL : find_pixmap(srv, sp->drawable);
            if (spm) pixmap_sync_shm_in(srv, spm);
            src_pix = sw ? sw->pixels : (spm ? spm->pixels : NULL);
            src_w = sw ? sw->w : (spm ? spm->w : 0);
            src_h = sw ? sw->h : (spm ? spm->h : 0);
        }
        uint32_t dst_or = (dp->format == X11_PICT_FMT_RGB24) ? 0xff000000u : 0u;
        int32_t off_x = src_x, off_y = src_y;
        if (len >= 64) {
            off_x -= ((int32_t)rd32(req + 32)) >> 16;
            off_y -= ((int32_t)rd32(req + 36)) >> 16;
        }
        int dmg_x0 = dst_w, dmg_y0 = dst_h, dmg_x1 = 0, dmg_y1 = 0;
        for (size_t t = 24; t + 40 <= len; t += 40) {
            double top = (double)(int32_t)rd32(req + t + 0) / 65536.0;
            double bot = (double)(int32_t)rd32(req + t + 4) / 65536.0;
            if (bot <= top) continue;
            double lp1x = (double)(int32_t)rd32(req + t + 8) / 65536.0;
            double lp1y = (double)(int32_t)rd32(req + t + 12) / 65536.0;
            double lp2x = (double)(int32_t)rd32(req + t + 16) / 65536.0;
            double lp2y = (double)(int32_t)rd32(req + t + 20) / 65536.0;
            double rp1x = (double)(int32_t)rd32(req + t + 24) / 65536.0;
            double rp1y = (double)(int32_t)rd32(req + t + 28) / 65536.0;
            double rp2x = (double)(int32_t)rd32(req + t + 32) / 65536.0;
            double rp2y = (double)(int32_t)rd32(req + t + 36) / 65536.0;
            double ldy = lp2y - lp1y, rdy = rp2y - rp1y;
            if (ldy == 0.0 || rdy == 0.0) continue;
            double lslope = (lp2x - lp1x) / ldy;
            double rslope = (rp2x - rp1x) / rdy;
            int iy0 = (int)top; if (top < 0.0 && (double)iy0 > top) iy0--;
            int iy1 = (int)bot; if ((double)iy1 < bot) iy1++;
            if (iy0 < 0) iy0 = 0;
            if (iy1 > dst_h) iy1 = dst_h;
            for (int y = iy0; y < iy1; ++y) {
                double ya = (double)y > top ? (double)y : top;
                double yb = (double)(y + 1) < bot ? (double)(y + 1) : bot;
                double dy_cov = yb - ya;
                if (dy_cov <= 0.0) continue;
                double ym = 0.5 * (ya + yb);
                double xl = lp1x + (ym - lp1y) * lslope;
                double xr = rp1x + (ym - rp1y) * rslope;
                if (xl > xr) { double tmp = xl; xl = xr; xr = tmp; }
                int ix0 = (int)xl; if (xl < 0.0 && (double)ix0 > xl) ix0--;
                int ix1 = (int)xr; if ((double)ix1 < xr) ix1++;
                if (ix0 < 0) ix0 = 0;
                if (ix1 > dst_w) ix1 = dst_w;
                if (ix0 >= ix1) continue;
                if (ix0 < dmg_x0) dmg_x0 = ix0;
                if (y < dmg_y0) dmg_y0 = y;
                if (ix1 > dmg_x1) dmg_x1 = ix1;
                if (y + 1 > dmg_y1) dmg_y1 = y + 1;
                // SIMD fast path for solid-fill interior spans (90%+ of rounded-rect/button/header pixels).
                if (!dp->has_clip && sp->is_solid && (op == 0 || op == 1 || op == 3)) {
                    int full_x0 = (int)xl; if ((double)full_x0 < xl) full_x0++;
                    int full_x1 = (int)xr; if (xr < 0.0 && (double)full_x1 > xr) full_x1--;
                    if (full_x0 < ix0) full_x0 = ix0;
                    if (full_x1 > ix1) full_x1 = ix1;
                    uint32_t *row = dst_pix + (size_t)y * (size_t)dst_w;
                    if (full_x0 < full_x1) {
                        uint32_t rcov = (uint32_t)(dy_cov * 255.0 + 0.5);
                        if (rcov > 255u) rcov = 255u;
                        uint32_t rsc = (rcov < 255u) ? mul_argb_a8(sp->fill_argb, rcov) : sp->fill_argb;
                        int span = full_x1 - full_x0;
                        if (op == 0) fill_row_u32(row + full_x0, span, dst_or);
                        else if (op == 1) fill_row_u32(row + full_x0, span, rsc | dst_or);
                        else blend_over_row_solid_u32(row + full_x0, span, rsc, dst_or);
                        // Left & right anti-aliased edge pixels only (at most 1 each).
                        for (int pass = 0; pass < 2; ++pass) {
                            int ex0 = pass == 0 ? ix0 : full_x1;
                            int ex1 = pass == 0 ? full_x0 : ix1;
                            for (int x = ex0; x < ex1; ++x) {
                                double xa = (double)x > xl ? (double)x : xl;
                                double xb = (double)(x + 1) < xr ? (double)(x + 1) : xr;
                                double cov_f = (xb - xa) * dy_cov;
                                if (cov_f <= 0.0) continue;
                                uint32_t cov = (uint32_t)(cov_f * 255.0 + 0.5);
                                if (cov > 255u) cov = 255u;
                                if (!cov) continue;
                                uint32_t sc = (cov < 255u) ? mul_argb_a8(sp->fill_argb, cov) : sp->fill_argb;
                                row[x] = blend_pixel(op, sc, row[x]) | dst_or;
                            }
                        }
                        continue;
                    }
                }
                for (int x = ix0; x < ix1; ++x) {
                    if (dp->has_clip && !pict_in_clip(dp, x, y)) continue;
                    double xa = (double)x > xl ? (double)x : xl;
                    double xb = (double)(x + 1) < xr ? (double)(x + 1) : xr;
                    double cov_f = (xb - xa) * dy_cov;
                    if (cov_f <= 0.0) continue;
                    uint32_t cov = (uint32_t)(cov_f * 255.0 + 0.5);
                    if (cov > 255u) cov = 255u;
                    if (cov == 0) continue;
                    uint32_t sc = sample_picture(sp, src_pix, src_w, src_h, off_x + x, off_y + y);
                    if (cov < 255u) sc = mul_argb_a8(sc, cov);
                    dst_pix[(size_t)y * (size_t)dst_w + (size_t)x] =
                        blend_pixel(op, sc, dst_pix[(size_t)y * (size_t)dst_w + (size_t)x]) | dst_or;
                }
            }
        }
        if (dw && dmg_x0 < dmg_x1 && dmg_y0 < dmg_y1)
            present_window_rect(srv, dw, dmg_x0, dmg_y0, dmg_x1 - dmg_x0, dmg_y1 - dmg_y0);
    } else if (minor == 17 && len >= 12) { // CreateGlyphSet
        uint32_t gsid = rd32(req + 4), fmt = rd32(req + 8);
        for (int i = 0; i < X11_MAX_GLYPHSETS; ++i) {
            if (!srv->glyphsets[i].used) {
                srv->glyphsets[i] = (X11GlyphSet){.used = 1, .id = gsid, .client_idx = cidx, .format = fmt};
                break;
            }
        }
    } else if (minor == 18 && len >= 12) { // ReferenceGlyphSet
        uint32_t gsid = rd32(req + 4);
        X11GlyphSet *orig = find_glyphset(srv, rd32(req + 8));
        if (orig) {
            for (int i = 0; i < X11_MAX_GLYPHSETS; ++i) {
                if (!srv->glyphsets[i].used) {
                    srv->glyphsets[i] = (X11GlyphSet){.used = 1, .id = gsid, .client_idx = cidx, .format = orig->format};
                    break;
                }
            }
        }
    } else if (minor == 19 && len >= 8) { // FreeGlyphSet
        free_glyphset(find_glyphset(srv, rd32(req + 4)));
    } else if (minor == 20 && len >= 12) { // AddGlyphs
        X11GlyphSet *gs = find_glyphset(srv, rd32(req + 4));
        uint32_t count = rd32(req + 8);
        if (!gs || count == 0) return;
        size_t ids_off = 12;
        size_t infos_off = ids_off + (size_t)count * 4u;
        size_t data_off = infos_off + (size_t)count * 12u;
        if (data_off > len) return;
        for (uint32_t i = 0; i < count; ++i) {
            uint32_t gid = rd32(req + ids_off + (size_t)i * 4u);
            const uint8_t *gi = req + infos_off + (size_t)i * 12u;
            uint16_t gw = rd16(gi + 0), gh = rd16(gi + 2);
            int16_t gx = rds16(gi + 4), gy = rds16(gi + 6);
            int16_t gxoff = rds16(gi + 8), gyoff = rds16(gi + 10);
            size_t stride = 0;
            if (gs->format == X11_PICT_FMT_A8) stride = pad4((size_t)gw);
            else if (gs->format == X11_PICT_FMT_A1) stride = pad4(((size_t)gw + 7u) / 8u);
            else stride = (size_t)gw * 4u;
            size_t gbytes = stride * (size_t)gh;
            if (data_off + gbytes > len) break;
            X11Glyph *slot = glyphset_find_glyph(gs, gid);
            if (!slot) {
                if (gs->count == gs->cap) {
                    size_t ncap = gs->cap ? gs->cap * 2 : 64;
                    X11Glyph *ng = realloc(gs->glyphs, ncap * sizeof(X11Glyph));
                    if (!ng) break;
                    gs->glyphs = ng;
                    gs->cap = ncap;
                }
                slot = &gs->glyphs[gs->count++];
                memset(slot, 0, sizeof(*slot));
            } else {
                free(slot->pixels);
                slot->pixels = NULL;
            }
            slot->id = gid; slot->w = gw; slot->h = gh;
            slot->x = gx; slot->y = gy; slot->x_off = gxoff; slot->y_off = gyoff;
            if (gw > 0 && gh > 0) {
                slot->pixels = calloc((size_t)gw * (size_t)gh, sizeof(uint32_t));
                if (slot->pixels) {
                    const uint8_t *src = req + data_off;
                    if (gs->format == X11_PICT_FMT_A8) {
                        for (int y = 0; y < gh; ++y)
                            for (int x = 0; x < gw; ++x)
                                slot->pixels[(size_t)y * gw + x] = ((uint32_t)src[(size_t)y * stride + x]) << 24;
                    } else if (gs->format == X11_PICT_FMT_A1) {
                        for (int y = 0; y < gh; ++y)
                            for (int x = 0; x < gw; ++x) {
                                uint8_t bit = (src[(size_t)y * stride + (x >> 3)] >> (x & 7)) & 1u;
                                slot->pixels[(size_t)y * gw + x] = bit ? 0xff000000u : 0u;
                            }
                    } else {
                        for (int y = 0; y < gh; ++y) {
                            const uint32_t *srow = (const uint32_t *)(src + (size_t)y * stride);
                            uint32_t *drow = slot->pixels + (size_t)y * gw;
                            for (int x = 0; x < gw; ++x) {
                                uint32_t px = srow[x];
                                uint32_t a = px >> 24;
                                if (a == 0 && (px & 0x00ffffffu)) {
                                    uint32_t r = (px >> 16) & 0xffu, g = (px >> 8) & 0xffu, b = px & 0xffu;
                                    a = (r + g + b + 1u) / 3u;
                                    px = (a << 24) | (px & 0x00ffffffu);
                                }
                                drow[x] = px;
                            }
                        }
                    }
                }
            }
            data_off += gbytes;
        }
    } else if (minor == 22 && len >= 8) { // FreeGlyphs
        X11GlyphSet *gs = find_glyphset(srv, rd32(req + 4));
        if (!gs) return;
        for (size_t off = 8; off + 4 <= len; off += 4) {
            uint32_t gid = rd32(req + off);
            for (size_t i = 0; i < gs->count; ++i) {
                if (gs->glyphs[i].id == gid) {
                    free(gs->glyphs[i].pixels);
                    gs->glyphs[i] = gs->glyphs[--gs->count];
                    memset(gs->hash, 0, sizeof(gs->hash));
                    break;
                }
            }
        }
    } else if ((minor == 23 || minor == 24 || minor == 25) && len >= 28) { // CompositeGlyphs8/16/32
        uint8_t op = req[4];
        X11Picture *sp = find_pict(srv, rd32(req + 8));
        X11Picture *dp = find_pict(srv, rd32(req + 12));
        X11GlyphSet *gs = find_glyphset(srv, rd32(req + 20));
        int16_t src_x = rds16(req + 24), src_y = rds16(req + 26);
        if (!sp || !dp || !gs) return;
        if (dp->has_clip && dp->clip_count == 0) return;
        X11Window *dw = find_win(srv, dp->drawable);
        X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, dp->drawable);
        if (dpm) pixmap_sync_shm_in(srv, dpm);
        uint32_t *dst_pix = dw ? ensure_win_pixels(dw) : (dpm ? dpm->pixels : NULL);
        int dst_w = dw ? dw->w : (dpm ? dpm->w : 0);
        int dst_h = dw ? dw->h : (dpm ? dpm->h : 0);
        if (!dst_pix) return;
        const uint32_t *src_pix = NULL; int src_w = 0, src_h = 0;
        if (!sp->is_solid) {
            X11Window *sw = find_win(srv, sp->drawable);
            X11Pixmap *spm = sw ? NULL : find_pixmap(srv, sp->drawable);
            if (spm) pixmap_sync_shm_in(srv, spm);
            src_pix = sw ? sw->pixels : (spm ? spm->pixels : NULL);
            src_w = sw ? sw->w : (spm ? spm->w : 0);
            src_h = sw ? sw->h : (spm ? spm->h : 0);
        }
        uint32_t dst_or = (dp->format == X11_PICT_FMT_RGB24) ? 0xff000000u : 0u;
        size_t elem_sz = minor == 23 ? 1u : (minor == 24 ? 2u : 4u);
        int pen_x = 0, pen_y = 0;
        int dmg_x0 = dst_w, dmg_y0 = dst_h, dmg_x1 = 0, dmg_y1 = 0;
        size_t pos = 28;
        while (pos + 8 <= len) {
            uint8_t n = req[pos];
            int16_t dlt_x = rds16(req + pos + 4), dlt_y = rds16(req + pos + 6);
            pos += 8;
            if (n == 255) { // switch glyphset
                if (pos + 4 > len) break;
                gs = find_glyphset(srv, rd32(req + pos));
                pos += 4;
                continue;
            }
            if (n == 0) break;
            pen_x += dlt_x;
            pen_y += dlt_y;
            size_t raw = (size_t)n * elem_sz;
            if (pos + raw > len) break;
            for (uint8_t i = 0; i < n; ++i) {
                uint32_t gid = elem_sz == 1 ? req[pos + i]
                               : (elem_sz == 2 ? rd16(req + pos + (size_t)i * 2u) : rd32(req + pos + (size_t)i * 4u));
                X11Glyph *g = glyphset_find_glyph(gs, gid);
                if (g) {
                    int gx0 = pen_x - g->x;
                    int gy0 = pen_y - g->y;
                    if (g->pixels && g->w > 0 && g->h > 0) {
                        int cx0 = gx0 < 0 ? -gx0 : 0;
                        int cy0 = gy0 < 0 ? -gy0 : 0;
                        int cx1 = gx0 + g->w > dst_w ? dst_w - gx0 : g->w;
                        int cy1 = gy0 + g->h > dst_h ? dst_h - gy0 : g->h;
                        if (cx0 < cx1 && cy0 < cy1) {
                            if (gx0 + cx0 < dmg_x0) dmg_x0 = gx0 + cx0;
                            if (gy0 + cy0 < dmg_y0) dmg_y0 = gy0 + cy0;
                            if (gx0 + cx1 > dmg_x1) dmg_x1 = gx0 + cx1;
                            if (gy0 + cy1 > dmg_y1) dmg_y1 = gy0 + cy1;
                            if (!dp->has_clip && sp->is_solid && op == 3) {
                                int span = cx1 - cx0;
                                for (int y = cy0; y < cy1; ++y) {
                                    blend_over_row_solid_mask_a8(
                                        dst_pix + (size_t)(gy0 + y) * dst_w + (gx0 + cx0),
                                        g->pixels + (size_t)y * g->w + cx0,
                                        span, sp->fill_argb, dst_or);
                                }
                            } else {
                                for (int y = cy0; y < cy1; ++y) {
                                    int ty = gy0 + y;
                                    for (int x = cx0; x < cx1; ++x) {
                                        int tx = gx0 + x;
                                        if (dp->has_clip && !pict_in_clip(dp, tx, ty)) continue;
                                        uint32_t ma = g->pixels[(size_t)y * g->w + x] >> 24;
                                        if (!ma) continue;
                                        uint32_t sc = sample_picture(sp, src_pix, src_w, src_h, src_x + tx, src_y + ty);
                                        sc = mul_argb_a8(sc, ma);
                                        dst_pix[(size_t)ty * dst_w + tx] = blend_pixel(op, sc, dst_pix[(size_t)ty * dst_w + tx]) | dst_or;
                                    }
                                }
                            }
                        }
                    }
                    pen_x += g->x_off;
                    pen_y += g->y_off;
                }
            }
            pos += pad4(raw);
        }
        if (dw && dmg_x0 < dmg_x1 && dmg_y0 < dmg_y1)
            present_window_rect(srv, dw, dmg_x0, dmg_y0, dmg_x1 - dmg_x0, dmg_y1 - dmg_y0);
    } else if (minor == 26 && len >= 20) { // FillRectangles
        uint8_t op = req[4];
        X11Picture *dp = find_pict(srv, rd32(req + 8));
        if (!dp) return;
        if (dp->has_clip && dp->clip_count == 0) return;
        uint32_t r = rd16(req + 12) >> 8, g = rd16(req + 14) >> 8;
        uint32_t b = rd16(req + 16) >> 8, a = rd16(req + 18) >> 8;
        uint32_t argb = (a << 24) | (r << 16) | (g << 8) | b;
        X11Window *dw = find_win(srv, dp->drawable);
        X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, dp->drawable);
        if (dpm) pixmap_sync_shm_in(srv, dpm);
        uint32_t *dst_pix = dw ? ensure_win_pixels(dw) : (dpm ? dpm->pixels : NULL);
        int dst_w = dw ? dw->w : (dpm ? dpm->w : 0);
        int dst_h = dw ? dw->h : (dpm ? dpm->h : 0);
        if (!dst_pix) return;
        uint32_t dst_or = (dp->format == X11_PICT_FMT_RGB24) ? 0xff000000u : 0u;
        for (size_t off = 20; off + 8 <= len; off += 8) {
            int16_t rx = rds16(req + off), ry = rds16(req + off + 2);
            uint16_t rw = rd16(req + off + 4), rh = rd16(req + off + 6);
            int x0 = rx < 0 ? 0 : rx, y0 = ry < 0 ? 0 : ry;
            int x1 = rx + rw > dst_w ? dst_w : rx + rw;
            int y1 = ry + rh > dst_h ? dst_h : ry + rh;
            if (x0 >= x1 || y0 >= y1) continue;
            if (!dp->has_clip && (op == 0 || op == 1 || op == 3)) {
                int span = x1 - x0;
                for (int ty = y0; ty < y1; ++ty) {
                    uint32_t *row = dst_pix + (size_t)ty * dst_w + x0;
                    if (op == 0) fill_row_u32(row, span, dst_or);
                    else if (op == 1) fill_row_u32(row, span, argb | dst_or);
                    else blend_over_row_solid_u32(row, span, argb, dst_or);
                }
            } else {
                for (int ty = y0; ty < y1; ++ty) {
                    for (int tx = x0; tx < x1; ++tx) {
                        if (!pict_in_clip(dp, tx, ty)) continue;
                        dst_pix[(size_t)ty * dst_w + tx] = blend_pixel(op, argb, dst_pix[(size_t)ty * dst_w + tx]) | dst_or;
                    }
                }
            }
            if (dw) present_window_rect(srv, dw, x0, y0, x1 - x0, y1 - y0);
        }
    } else if (minor == 33 && len >= 16) { // CreateSolidFill
        uint32_t pid = rd32(req + 4);
        uint32_t r = rd16(req + 8) >> 8, g = rd16(req + 10) >> 8;
        uint32_t b = rd16(req + 12) >> 8, a = rd16(req + 14) >> 8;
        for (int i = 0; i < X11_MAX_PICTS; ++i) {
            if (!srv->picts[i].used) {
                srv->picts[i] = (X11Picture){
                    .used = 1, .id = pid, .client_idx = cidx, .is_solid = 1, .fill_argb = (a << 24) | (r << 16) | (g << 8) | b
                };
                break;
            }
        }
    } else if (minor == 34 && len >= 28) { // CreateLinearGradient
        uint32_t pid = rd32(req + 4);
        int32_t x1 = (int32_t)rd32(req + 8), y1 = (int32_t)rd32(req + 12);
        int32_t x2 = (int32_t)rd32(req + 16), y2 = (int32_t)rd32(req + 20);
        uint32_t nstops = rd32(req + 24);
        size_t colors_off = 28u + (size_t)nstops * 4u;
        uint32_t c0 = 0xffe8e8e8u, c1 = 0xffd8d8d8u;
        if (nstops >= 1 && colors_off + (size_t)nstops * 8u <= len) {
            const uint8_t *p0 = req + colors_off;
            const uint8_t *p1 = req + colors_off + (size_t)(nstops - 1u) * 8u;
            c0 = ((uint32_t)(rd16(p0 + 6) >> 8) << 24) | ((uint32_t)(rd16(p0 + 0) >> 8) << 16)
                 | ((uint32_t)(rd16(p0 + 2) >> 8) << 8) | (uint32_t)(rd16(p0 + 4) >> 8);
            c1 = ((uint32_t)(rd16(p1 + 6) >> 8) << 24) | ((uint32_t)(rd16(p1 + 0) >> 8) << 16)
                 | ((uint32_t)(rd16(p1 + 2) >> 8) << 8) | (uint32_t)(rd16(p1 + 4) >> 8);
        }
        for (int i = 0; i < X11_MAX_PICTS; ++i) {
            if (!srv->picts[i].used) {
                srv->picts[i] = (X11Picture){
                    .used = 1, .id = pid, .client_idx = cidx, .is_grad = 1,
                    .g_x1 = x1, .g_y1 = y1, .g_x2 = x2, .g_y2 = y2, .g_c0 = c0, .g_c1 = c1,
                };
                break;
            }
        }
    }
}

static void handle_shm(X11Server *srv, X11Client *c, int cidx, const uint8_t *req, size_t len) {
    uint8_t minor = req[1];
    if (minor == 0) { // QueryVersion
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = 1; // shared_pixmaps
        wr16(rep + 2, c->seq);
        wr16(rep + 8, 1);  // major
        wr16(rep + 10, 2); // minor (1.2 supports AttachFd!)
        rep[16] = 2;       // pixmap_format = ZPixmap
        client_write(c, rep, 32);
    } else if (minor == 1 && len >= 16) { // Attach (SysV shmid)
        uint32_t seg = rd32(req + 4);
        int32_t shmid = (int32_t)rd32(req + 8);
        if (srv->io.open_sysv_shm) {
            size_t sz = 0;
            int64_t fd = srv->io.open_sysv_shm(srv->io.ctx, shmid, &sz);
            if (fd >= 0) {
                for (int i = 0; i < X11_MAX_SHMS; ++i) {
                    if (!srv->shms[i].used) {
                        srv->shms[i] = (X11ShmSeg){.used = 1, .id = seg, .client_idx = cidx, .fd = fd};
                        return;
                    }
                }
                if (srv->io.close) srv->io.close(srv->io.ctx, fd);
            }
        }
    } else if (minor == 6 && len >= 12) { // AttachFd
        uint32_t seg = rd32(req + 4);
        int64_t fd = -1;
        if (c->in_fd_count > 0) {
            fd = c->in_fds[0];
            memmove(c->in_fds, c->in_fds + 1, (c->in_fd_count - 1) * sizeof(int64_t));
            c->in_fd_count--;
        }
        if (fd >= 0) {
            for (int i = 0; i < X11_MAX_SHMS; ++i) {
                if (!srv->shms[i].used) {
                    srv->shms[i] = (X11ShmSeg){.used = 1, .id = seg, .client_idx = cidx, .fd = fd};
                    return;
                }
            }
            if (srv->io.close) srv->io.close(srv->io.ctx, fd);
        }
    } else if (minor == 2 && len >= 8) { // Detach
        X11ShmSeg *s = find_shm(srv, rd32(req + 4));
        if (s) {
            if (s->view && srv->io.unmap_fd) srv->io.unmap_fd(srv->io.ctx, s->view, s->size);
            if (s->fd >= 0 && srv->io.close) srv->io.close(srv->io.ctx, s->fd);
            memset(s, 0, sizeof(*s));
        }
    } else if (minor == 5 && len >= 28) { // CreatePixmap
        uint32_t pid = rd32(req + 4);
        uint16_t pw = rd16(req + 12), ph = rd16(req + 14);
        uint8_t depth = req[16];
        uint32_t seg = rd32(req + 20), off = rd32(req + 24);
        for (int i = 0; i < X11_MAX_PIXMAPS; ++i) {
            if (!srv->pixmaps[i].used) {
                srv->pixmaps[i] = (X11Pixmap){
                    .used = 1, .id = pid, .client_idx = cidx, .w = pw, .h = ph, .depth = depth,
                    .pixels = calloc((size_t)pw * (size_t)ph, sizeof(uint32_t)),
                    .shm_seg = seg, .shm_off = off,
                };
                break;
            }
        }
    } else if (minor == 3 && len >= 40) { // PutImage
        uint32_t drw = rd32(req + 4);
        X11GC *gc = find_gc(srv, rd32(req + 8));
        uint16_t tw = rd16(req + 12), th = rd16(req + 14);
        uint16_t sx = rd16(req + 16), sy = rd16(req + 18);
        uint16_t sw = rd16(req + 20), sh = rd16(req + 22);
        int16_t dx = rds16(req + 24), dy = rds16(req + 26);
        uint8_t depth = req[28];
        uint8_t send_ev = req[30];
        uint32_t seg = rd32(req + 32), off = rd32(req + 36);
        int clip_empty = (gc && gc->has_clip && gc->clip_count == 0);
        X11ShmSeg *s = clip_empty ? NULL : find_shm(srv, seg);
        size_t stride = depth == 8 ? pad4((size_t)tw) : (size_t)tw * 4u;
        const uint8_t *raw = s ? shm_ensure_mapped(srv, s, off, stride * (size_t)th) : NULL;
        if (raw) {
            X11Window *dw = find_win(srv, drw);
            X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, drw);
            uint32_t *dst_pix = dw ? ensure_win_pixels(dw) : (dpm ? dpm->pixels : NULL);
            int dst_w = dw ? dw->w : (dpm ? dpm->w : 0);
            int dst_h = dw ? dw->h : (dpm ? dpm->h : 0);
            if (dst_pix) {
                int x0 = dx < 0 ? -dx : 0, y0 = dy < 0 ? -dy : 0;
                int x1 = sw, y1 = sh;
                if (dx + x1 > dst_w) x1 = dst_w - dx;
                if (sx + x1 > tw) x1 = tw - sx;
                if (dy + y1 > dst_h) y1 = dst_h - dy;
                if (sy + y1 > th) y1 = th - sy;
                if (x0 < x1 && y0 < y1) {
                    int span = x1 - x0;
                    int has_clip = (gc && gc->has_clip);
                    for (int y = y0; y < y1; ++y) {
                        int ty = dy + y, fy = sy + y;
                        uint32_t *drow = dst_pix + (size_t)ty * dst_w + (dx + x0);
                        if (depth == 8) {
                            const uint8_t *srow = raw + (size_t)fy * stride + (sx + x0);
                            for (int x = 0; x < span; ++x)
                                if (!has_clip || gc_in_clip(gc, dx + x0 + x, ty))
                                    drow[x] = ((uint32_t)srow[x]) << 24;
                        } else if (!has_clip) {
                            copy_row_u32(drow, ((const uint32_t *)raw) + (size_t)fy * tw + (sx + x0), span, depth == 24);
                        } else {
                            const uint32_t *srow = ((const uint32_t *)raw) + (size_t)fy * tw + (sx + x0);
                            uint32_t or_a = depth == 24 ? 0xff000000u : 0u;
                            for (int x = 0; x < span; ++x)
                                if (gc_in_clip(gc, dx + x0 + x, ty)) drow[x] = srow[x] | or_a;
                        }
                    }
                    if (dw) present_window_rect(srv, dw, dx + x0, dy + y0, span, y1 - y0);
                }
            }
        }
        if (send_ev) {
            uint8_t ev[32] = {0};
            ev[0] = EXT_SHM_EVT; // ShmCompletion
            wr16(ev + 2, c->seq);
            wr32(ev + 4, drw);
            wr16(ev + 8, minor);
            ev[10] = EXT_SHM;
            wr32(ev + 12, seg);
            wr32(ev + 16, off);
            client_send_event(c, ev);
        }
    } else if (minor == 4 && len >= 32) { // ShmGetImage
        uint32_t drw = rd32(req + 4);
        int16_t gx = rds16(req + 8), gy = rds16(req + 10);
        uint16_t gw = rd16(req + 12), gh = rd16(req + 14);
        uint32_t seg = rd32(req + 24), off = rd32(req + 28);
        X11Window *dw = find_win(srv, drw);
        X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, drw);
        uint8_t depth = dw ? dw->depth : (dpm ? dpm->depth : 24);
        uint32_t vis = dw ? dw->visual : X11_VIS_RGB24;
        const uint32_t *spix = dw ? dw->pixels : (dpm ? dpm->pixels : NULL);
        int src_w = dw ? dw->w : (dpm ? dpm->w : 0);
        int src_h = dw ? dw->h : (dpm ? dpm->h : 0);
        size_t nbytes = (size_t)gw * (size_t)gh * 4u;
        X11ShmSeg *s = find_shm(srv, seg);
        size_t need = (size_t)off + nbytes;
        if (s && s->fd >= 0 && srv->io.map_fd) {
            if (!s->view || s->size < need) {
                if (s->view && srv->io.unmap_fd) srv->io.unmap_fd(srv->io.ctx, s->view, s->size);
                s->view = srv->io.map_fd(srv->io.ctx, s->fd, need);
                s->size = s->view ? need : 0;
            }
            if (s->view) {
                uint32_t *dst = (uint32_t *)(s->view + off);
                for (int y = 0; y < gh; ++y) {
                    int sy = gy + y;
                    for (int x = 0; x < gw; ++x) {
                        int sx = gx + x;
                        uint32_t px = (spix && sx >= 0 && sx < src_w && sy >= 0 && sy < src_h)
                                          ? spix[(size_t)sy * src_w + sx]
                                          : 0xffffffffu;
                        dst[(size_t)y * gw + x] = px;
                    }
                }
            }
        }
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = depth;
        wr16(rep + 2, c->seq);
        wr32(rep + 8, vis);
        wr32(rep + 12, (uint32_t)nbytes);
        client_write(c, rep, 32);
    }
}

static X11Window *find_parent_host(X11Server *srv, const X11Window *w, int *ox, int *oy) {
    if (!w || w->parent_id == X11_ROOT_WIN || w->parent_id == 0) return NULL;
    int dx = w->x, dy = w->y;
    X11Window *cur = find_win(srv, w->parent_id);
    for (int guard = 0; guard < 32 && cur; ++guard) {
        if (cur->host_win_id) {
            if (ox) *ox = dx;
            if (oy) *oy = dy;
            return cur;
        }
        dx += cur->x;
        dy += cur->y;
        if (cur->parent_id == X11_ROOT_WIN || cur->parent_id == 0) break;
        cur = find_win(srv, cur->parent_id);
    }
    return NULL;
}

static void sync_gpu_window_pos(X11Server *srv, X11Window *w) {
    if (!w || !w->gpu_res || !w->host_win_id || !srv->hal.win_set_position) return;
    int ox = 0, oy = 0;
    if (!find_parent_host(srv, w, &ox, &oy)) return;
    if (!w->gpu_pos_set || w->gpu_ox != ox || w->gpu_oy != oy) {
        w->gpu_ox = (int16_t)ox;
        w->gpu_oy = (int16_t)oy;
        w->gpu_pos_set = 1;
        srv->hal.win_set_position(srv->hal.ctx, w->host_win_id, ox, oy);
    }
}

static void wv_free_slot(X11WebViewState *wv) {
    if (!wv || !wv->used) return;
    free(wv->create_json);
    free(wv->ua_json);
    free(wv->load_json);
    free(wv->geom_json);
    for (uint8_t i = 0; i < wv->reg_count; ++i) free(wv->reg_jsons[i]);
    for (uint8_t i = 0; i < wv->script_count; ++i) free(wv->script_jsons[i]);
    *wv = (X11WebViewState){0};
}

static int wv_json_str(const char *json, size_t len, const char *key, char *out, size_t cap) {
    size_t klen = strlen(key);
    for (size_t i = 0; i + klen < len; ++i) {
        if (memcmp(json + i, key, klen) == 0) {
            size_t p = i + klen, n = 0;
            while (p < len && json[p] != '"' && n + 1 < cap) out[n++] = json[p++];
            out[n] = '\0';
            return 1;
        }
    }
    return 0;
}

static int wv_json_int(const char *json, size_t len, const char *key, int32_t *out) {
    size_t klen = strlen(key);
    for (size_t i = 0; i + klen < len; ++i) {
        if (memcmp(json + i, key, klen) == 0) {
            size_t p = i + klen;
            while (p < len && (json[p] == ' ' || json[p] == '\t')) ++p;
            int neg = 0;
            if (p < len && json[p] == '-') { neg = 1; ++p; }
            if (p >= len || json[p] < '0' || json[p] > '9') return 0;
            int32_t v = 0;
            while (p < len && json[p] >= '0' && json[p] <= '9') { v = v * 10 + (json[p++] - '0'); }
            *out = neg ? -v : v;
            return 1;
        }
    }
    return 0;
}

static char *wv_dup(const char *s, size_t len) {
    char *p = malloc(len + 1);
    if (!p) return NULL;
    memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

static void wv_fold_cmd(X11Server *srv, const char *json, size_t len) {
    char op[32];
    int32_t id = 0;
    if (!wv_json_str(json, len, "\"op\":\"", op, sizeof(op))) return;
    if (strcmp(op, "ua") == 0 && (!wv_json_int(json, len, "\"id\":", &id) || id <= 0)) {
        free(srv->wv_global_ua_json);
        srv->wv_global_ua_json = wv_dup(json, len);
        return;
    }
    if (!wv_json_int(json, len, "\"id\":", &id) || id <= 0) return;
    X11WebViewState *slot = NULL, *empty = NULL;
    for (int i = 0; i < X11_MAX_WEBVIEWS; ++i) {
        if (srv->webviews[i].used && srv->webviews[i].id == id) { slot = &srv->webviews[i]; break; }
        if (!srv->webviews[i].used && !empty) empty = &srv->webviews[i];
    }
    if (strcmp(op, "destroy") == 0) {
        if (slot) wv_free_slot(slot);
        return;
    }
    if (strcmp(op, "js") == 0 || strcmp(op, "eval") == 0) return; // ephemeral JS execution: do not replay on restore
    if (!slot) {
        if (!empty) return;
        slot = empty;
        *slot = (X11WebViewState){.used = 1, .id = id};
    }
    if (strcmp(op, "create") == 0) {
        free(slot->create_json);
        slot->create_json = wv_dup(json, len);
    } else if (strcmp(op, "ua") == 0) {
        free(slot->ua_json);
        slot->ua_json = wv_dup(json, len);
    } else if (strcmp(op, "load") == 0 || strcmp(op, "html") == 0 || strcmp(op, "load_uri") == 0) {
        free(slot->load_json);
        slot->load_json = wv_dup(json, len);
    } else if (strcmp(op, "rect") == 0 || strcmp(op, "geom") == 0) {
        free(slot->geom_json);
        slot->geom_json = wv_dup(json, len);
    } else if (strcmp(op, "reg") == 0) {
        for (uint8_t i = 0; i < slot->reg_count; ++i)
            if (slot->reg_jsons[i] && strlen(slot->reg_jsons[i]) == len &&
                memcmp(slot->reg_jsons[i], json, len) == 0) return;
        if (slot->reg_count < X11_MAX_WV_REGS) {
            char *cp = wv_dup(json, len);
            if (cp) slot->reg_jsons[slot->reg_count++] = cp;
        }
    } else if (strcmp(op, "add_script") == 0) {
        for (uint8_t i = 0; i < slot->script_count; ++i)
            if (slot->script_jsons[i] && strlen(slot->script_jsons[i]) == len &&
                memcmp(slot->script_jsons[i], json, len) == 0) return;
        if (slot->script_count < X11_MAX_WV_SCRIPTS) {
            char *cp = wv_dup(json, len);
            if (cp) slot->script_jsons[slot->script_count++] = cp;
        }
    }
}

static void handle_vmia_webview(X11Server *srv, int cidx, const uint8_t *req, size_t len) {
    uint8_t minor = req[1];
    if (minor == 1) { // Register this X11 client connection as the active WebView bridge
        srv->webview_client = cidx;
    } else if (minor == 2 && len >= 8) { // Send JSON command to host browser iframe manager
        srv->webview_client = cidx;
        uint32_t plen = rd32(req + 4);
        if (8u + (size_t)plen <= len) {
            wv_fold_cmd(srv, (const char *)(req + 8), plen);
            if (srv->hal.webview_cmd)
                srv->hal.webview_cmd(srv->hal.ctx, (const char *)(req + 8), plen);
        }
    }
}

static void handle_vmia_gpu(X11Server *srv, X11Client *c, const uint8_t *req, size_t len) {
    uint8_t minor = req[1];
    if (minor == 1 && len >= 12) { // PresentGpu(win, w, h) [+ optional SCM_RIGHTS dmabuf fd on first/resize frame]
        uint32_t wid = rd32(req + 4);
        uint16_t gw = rd16(req + 8), gh = rd16(req + 10);
        X11Window *w = find_win(srv, wid);
        if (c->in_fd_count > 0) {
            int64_t fd = c->in_fds[0];
            memmove(c->in_fds, c->in_fds + 1, (c->in_fd_count - 1) * sizeof(int64_t));
            c->in_fd_count--;
            uint32_t res = srv->io.dmabuf_resource ? srv->io.dmabuf_resource(srv->io.ctx, fd) : 0;
            if (srv->io.close) srv->io.close(srv->io.ctx, fd);
            if (w && res) w->gpu_res = res;
        }
        if (!w || !w->gpu_res || !srv->hal.win_present_gpu || gw == 0 || gh == 0) return;
        if (!w->host_win_id && srv->hal.win_create) {
            int ox = 0, oy = 0;
            X11Window *host = find_parent_host(srv, w, &ox, &oy);
            if (host && host->host_win_id) {
                uint32_t slot_idx = (uint32_t)(w - srv->windows) + 1u;
                uint32_t hwid = X11_WIN_ID_FLAG | slot_idx;
                HostPopupPlacement popup = {host->host_win_id, ox, oy};
                HostWindowPolicy policy = {0};
                if (srv->hal.win_create(srv->hal.ctx, hwid, gw, gh, "", 1, popup, policy) == 0) {
                    w->host_win_id = hwid;
                    w->gpu_pos_set = 0; // force exact win_set_position (overrides desktop.mjs 0,0 centering)
                }
            }
        }
        if (w->host_win_id) {
            sync_gpu_window_pos(srv, w);
            srv->hal.win_present_gpu(srv->hal.ctx, w->host_win_id, w->gpu_res, gw, gh, 1, 0);
        }
    }
}

// ── Core Request Dispatch ────────────────────────────────────────────────────

static void win_root_pos(X11Server *srv, const X11Window *w, int *rx, int *ry) {
    int x = 0, y = 0;
    const X11Window *cur = w;
    for (int depth = 0; depth < 16 && cur && cur->id != X11_ROOT_WIN; ++depth) {
        x += cur->x;
        y += cur->y;
        cur = find_win(srv, cur->parent_id);
    }
    *rx = x;
    *ry = y;
}

static uint32_t direct_child_toward(X11Server *srv, uint32_t parent_id, uint32_t desc_id) {
    if (!desc_id || desc_id == parent_id) return 0;
    const X11Window *cur = find_win(srv, desc_id);
    for (int depth = 0; depth < 16 && cur && cur->id != X11_ROOT_WIN; ++depth) {
        if (cur->parent_id == parent_id) return cur->id;
        cur = find_win(srv, cur->parent_id);
    }
    return 0;
}

static int win_is_descendant(X11Server *srv, uint32_t id, uint32_t ancestor) {
    if (!id || !ancestor) return 0;
    for (int depth = 0; id && depth < 64; ++depth) {
        if (id == ancestor) return 1;
        X11Window *w = find_win(srv, id);
        if (!w || w->parent_id == X11_ROOT_WIN || w->parent_id == 0) break;
        id = w->parent_id;
    }
    return 0;
}

static void clear_unmapped_refs(X11Server *srv, X11Window *w) {
    if (!w) return;
    if (win_is_descendant(srv, srv->grab_win, w->id)) srv->grab_win = 0;
    if (win_is_descendant(srv, srv->drag_win, w->id)) srv->drag_win = 0;
    if (win_is_descendant(srv, srv->pointer_win, w->id)) srv->pointer_win = X11_ROOT_WIN;
    if (win_is_descendant(srv, srv->focus_win, w->id)) {
        uint32_t next_focus = X11_ROOT_WIN;
        for (int i = X11_MAX_WINDOWS - 1; i >= 1; --i) {
            X11Window *cand = &srv->windows[i];
            if (cand->used && cand->mapped && cand->id != w->id && cand->parent_id == X11_ROOT_WIN &&
                !cand->override_redirect && cand->cls == 1) {
                next_focus = cand->id;
                break;
            }
        }
        srv->focus_win = next_focus;
    }
    for (int i = 1; i < X11_MAX_WINDOWS; ++i) {
        X11Window *ch = &srv->windows[i];
        if (ch->used && ch->id != w->id && ch->host_win_id && ch->gpu_res && win_is_descendant(srv, ch->id, w->id)) {
            if (srv->hal.win_destroy) srv->hal.win_destroy(srv->hal.ctx, ch->host_win_id);
            ch->host_win_id = 0;
            ch->gpu_pos_set = 0;
        }
    }
}

static void handle_request(X11Server *srv, X11Client *c, int cidx, const uint8_t *req, size_t len) {
    uint8_t op = req[0];
    c->seq++;

    if (srv->opt.debug) {
        fprintf(stderr, "[x11] c=%d seq=%u op=%u minor=%u len=%zu\n", cidx, c->seq, op, req[1], len);
    }

    switch (op) {
    case 1: { // CreateWindow
        if (len < 32) break;
        uint8_t depth = req[1];
        uint32_t wid = rd32(req + 4);
        uint32_t parent = rd32(req + 8);
        int16_t x = rds16(req + 12), y = rds16(req + 14);
        uint16_t w = rd16(req + 16), h = rd16(req + 18);
        uint16_t cls = rd16(req + 22);
        uint32_t vis = rd32(req + 24);
        uint32_t mask = rd32(req + 28);
        X11Window *slot = NULL;
    for (int i = 0; i < X11_MAX_WINDOWS; ++i)
            if (!srv->windows[i].used) {
                slot = &srv->windows[i];
                if (i + 1 > srv->win_hi) srv->win_hi = i + 1;
                break;
            }
        if (!slot) { client_send_error(c, 11, wid, 0, op); break; }
        *slot = (X11Window){
            .used = 1, .id = wid, .parent_id = parent, .client_idx = cidx,
            .x = x, .y = y, .w = w ? w : 1, .h = h ? h : 1,
            .depth = depth ? depth : 24, .cls = cls, .visual = vis ? vis : X11_VIS_RGB24,
            .z_order = ++srv->next_z, .first_child = -1, .next_sibling = -1,
        };
        win_link_child(srv, slot);
        size_t voff = 32;
        for (int bit = 0; bit < 15 && voff + 4 <= len; ++bit) {
            if (!(mask & (1u << bit))) continue;
            uint32_t val = rd32(req + voff);
            voff += 4;
            if (bit == 1) slot->bg_pixel = val;
            else if (bit == 9) slot->override_redirect = val ? 1 : 0;
            else if (bit == 11) slot->event_mask = val;
        }
        break;
    }
    case 2: { // ChangeWindowAttributes
        if (len < 12) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        if (!w) break;
        uint32_t mask = rd32(req + 8);
        size_t voff = 12;
        for (int bit = 0; bit < 15 && voff + 4 <= len; ++bit) {
            if (!(mask & (1u << bit))) continue;
            uint32_t val = rd32(req + voff);
            voff += 4;
            if (bit == 1) w->bg_pixel = val;
            else if (bit == 9) w->override_redirect = val ? 1 : 0;
            else if (bit == 11) w->event_mask = val;
        }
        break;
    }
    case 3: { // GetWindowAttributes
        X11Window *w = find_win(srv, rd32(req + 4));
        uint8_t rep[44] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 3); // 12 extra bytes
        wr32(rep + 8, w ? w->visual : X11_VIS_RGB24);
        wr16(rep + 12, w ? w->cls : 1);
        wr32(rep + 24, X11_DEF_CMAP);
        rep[28] = 1; // map_is_installed
        rep[29] = (w && w->mapped) ? 2 : 0; // IsViewable : IsUnmapped
        wr32(rep + 36, w ? w->event_mask : 0);
        client_write(c, rep, 44);
        break;
    }
    case 4: { // DestroyWindow
        if (len < 8) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        if (w && w->id != X11_ROOT_WIN) {
            if (w->mapped && !w->host_win_id) present_window(srv, w);
            destroy_window_tree(srv, w, 0);
        }
        break;
    }
    case 7: { // ReparentWindow
        if (len < 16) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        if (w) {
            win_unlink_child(srv, w);
            w->parent_id = rd32(req + 8);
            w->x = rds16(req + 12);
            w->y = rds16(req + 14);
            win_link_child(srv, w);
        }
        break;
    }
    case 8: { // MapWindow
        if (len < 8) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        if (!w || w->id == X11_ROOT_WIN) break;
        w->mapped = 1;
        if (w->parent_id == X11_ROOT_WIN && w->cls != 2 && !w->host_win_id && srv->hal.win_create) {
            uint32_t slot_idx = (uint32_t)(w - srv->windows) + 1u;
            uint32_t hwid = X11_WIN_ID_FLAG | slot_idx;
            HostPopupPlacement popup = {0, w->x, w->y};
            if (w->override_redirect) {
                X11Window *owner = find_win(srv, srv->focus_win);
                if (owner) {
                    int dummy_x = 0, dummy_y = 0;
                    owner = find_parent_host(srv, owner, &dummy_x, &dummy_y);
                }
                if (!owner || !owner->host_win_id || owner->override_redirect) {
                    owner = NULL;
                    for (int i = X11_MAX_WINDOWS - 1; i >= 1; --i) {
                        X11Window *cand = &srv->windows[i];
                        if (cand->used && cand->mapped && cand->host_win_id && !cand->override_redirect &&
                            cand->parent_id == X11_ROOT_WIN && cand->id != w->id) {
                            owner = cand;
                            break;
                        }
                    }
                }
                if (owner && owner->host_win_id) {
                    popup.parent_id = owner->host_win_id;
                    popup.x = w->x - owner->x;
                    popup.y = w->y - owner->y;
                }
            }
            HostWindowPolicy policy = {.native_resize = 1};
            if (srv->hal.win_create(srv->hal.ctx, hwid, w->w, w->h, "X11", w->override_redirect, popup, policy) == 0) {
                w->host_win_id = hwid;
                // Apply any title set before MapWindow
                for (size_t i = 0; i < w->prop_count; ++i)
                    update_window_title_from_prop(srv, w, w->props[i].atom, w->props[i].data, w->props[i].len);
            }
        }
        send_map_notify(srv, w);
        send_configure_notify(srv, w);
        send_expose(srv, w);
        present_window(srv, w);
        break;
    }
    case 9: { // MapSubwindows
        if (len < 8) break;
        uint32_t pid = rd32(req + 4);
    for (int i = 0; i < X11_MAX_WINDOWS; ++i) {
            X11Window *ch = &srv->windows[i];
            if (!ch->used || ch->parent_id != pid || ch->mapped) continue;
            ch->mapped = 1;
            send_map_notify(srv, ch);
            send_expose(srv, ch);
        }
        break;
    }
    case 10: { // UnmapWindow
        if (len < 8) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        if (w && w->mapped) {
            w->mapped = 0;
            clear_unmapped_refs(srv, w);
            send_unmap_notify(srv, w);
            if (w->host_win_id && srv->hal.win_destroy) {
                srv->hal.win_destroy(srv->hal.ctx, w->host_win_id);
                w->host_win_id = 0;
                w->gpu_pos_set = 0;
            } else {
                present_window(srv, w);
            }
        }
        break;
    }
    case 11: { // UnmapSubwindows
        if (len < 8) break;
        uint32_t pid = rd32(req + 4);
        int any_unmapped = 0;
        for (int i = 0; i < X11_MAX_WINDOWS; ++i) {
            X11Window *ch = &srv->windows[i];
            if (!ch->used || ch->parent_id != pid || !ch->mapped) continue;
            ch->mapped = 0;
            clear_unmapped_refs(srv, ch);
            send_unmap_notify(srv, ch);
            any_unmapped = 1;
        }
        if (any_unmapped) {
            X11Window *pw = find_win(srv, pid);
            if (pw) present_window(srv, pw);
        }
        break;
    }
    case 12: { // ConfigureWindow
        if (len < 12) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        if (!w) break;
        uint16_t mask = rd16(req + 8);
        size_t voff = 12;
        int resized = 0, moved = 0, restacked = 0;
        int16_t old_x = w->x, old_y = w->y;
        uint16_t old_w = w->w, old_h = w->h;
        if ((mask & 1) && voff + 4 <= len) { int16_t nx = (int16_t)rd32(req + voff); if (nx != w->x) { w->x = nx; moved = 1; } voff += 4; }
        if ((mask & 2) && voff + 4 <= len) { int16_t ny = (int16_t)rd32(req + voff); if (ny != w->y) { w->y = ny; moved = 1; } voff += 4; }
        if ((mask & 4) && voff + 4 <= len) { uint16_t nw = (uint16_t)rd32(req + voff); if (nw && nw != w->w) { w->w = nw; resized = 1; } voff += 4; }
        if ((mask & 8) && voff + 4 <= len) { uint16_t nh = (uint16_t)rd32(req + voff); if (nh && nh != w->h) { w->h = nh; resized = 1; } voff += 4; }
        if ((mask & 16) && voff + 4 <= len) { voff += 4; } // border-width
        uint32_t sib_id = 0;
        if ((mask & 32) && voff + 4 <= len) { sib_id = rd32(req + voff); voff += 4; }
        if ((mask & 64) && voff + 4 <= len) {
            uint8_t mode = (uint8_t)(rd32(req + voff) & 0xffu);
            X11Window *sib = sib_id ? find_win(srv, sib_id) : NULL;
            if (mode == 0 /* Above */) {
                w->z_order = sib ? (sib->z_order + 1u) : ++srv->next_z;
                if (w->z_order > srv->next_z) srv->next_z = w->z_order;
                restacked = 1;
            } else if (mode == 1 /* Below */) {
                w->z_order = (sib && sib->z_order > 0) ? (sib->z_order - 1u) : 0u;
                restacked = 1;
            }
        }
        if (resized && w->host_win_id && srv->hal.win_set_content_size)
            srv->hal.win_set_content_size(srv->hal.ctx, w->host_win_id, w->w, w->h);
        if (moved) {
            if (w->override_redirect && w->host_win_id && srv->hal.win_set_position) {
                X11Window *owner = find_win(srv, srv->focus_win);
                if (owner) {
                    int dummy_x = 0, dummy_y = 0;
                    owner = find_parent_host(srv, owner, &dummy_x, &dummy_y);
                }
                if (owner && owner->host_win_id && !owner->override_redirect) {
                    srv->hal.win_set_position(srv->hal.ctx, w->host_win_id, w->x - owner->x, w->y - owner->y);
                }
            }
            for (int i = 0; i < srv->win_hi; ++i)
                if (srv->windows[i].used && srv->windows[i].gpu_res && srv->windows[i].host_win_id)
                    sync_gpu_window_pos(srv, &srv->windows[i]);
        }
        send_configure_notify(srv, w);
        if (w->mapped && (resized || moved || restacked)) {
            if (resized) send_expose(srv, w);
            if ((moved || resized) && w->parent_id != X11_ROOT_WIN) {
                X11Window *pw = find_win(srv, w->parent_id);
                if (pw) present_window_rect(srv, pw, old_x, old_y, old_w, old_h);
            }
            present_window(srv, w);
        }
        break;
    }
    case 14: { // GetGeometry
        uint32_t did = rd32(req + 4);
        X11Window *w = find_win(srv, did);
        X11Pixmap *pm = w ? NULL : find_pixmap(srv, did);
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = w ? w->depth : (pm ? pm->depth : 24);
        wr16(rep + 2, c->seq);
        wr32(rep + 8, X11_ROOT_WIN);
        wr16(rep + 12, w ? (uint16_t)w->x : 0);
        wr16(rep + 14, w ? (uint16_t)w->y : 0);
        wr16(rep + 16, w ? w->w : (pm ? pm->w : (uint16_t)srv->screen_w));
        wr16(rep + 18, w ? w->h : (pm ? pm->h : (uint16_t)srv->screen_h));
        client_write(c, rep, 32);
        break;
    }
    case 15: { // QueryTree
        uint32_t wid = rd32(req + 4);
        X11Window *w = find_win(srv, wid);
        uint32_t children[X11_MAX_WINDOWS];
        uint16_t n = 0;
    for (int i = 0; i < X11_MAX_WINDOWS; ++i)
            if (srv->windows[i].used && srv->windows[i].parent_id == wid && srv->windows[i].id != wid)
                children[n++] = srv->windows[i].id;
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, n);
        wr32(rep + 8, X11_ROOT_WIN);
        wr32(rep + 12, w ? w->parent_id : 0);
        wr16(rep + 16, n);
        client_write(c, rep, 32);
        if (n > 0) client_write(c, children, (size_t)n * 4);
        break;
    }
    case 16: { // InternAtom
        if (len < 8) break;
        uint16_t nlen = rd16(req + 4);
        if (8u + nlen > len) break;
        uint32_t a = intern_atom(srv, (const char *)(req + 8), nlen, req[1]);
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 8, a);
        client_write(c, rep, 32);
        break;
    }
    case 17: { // GetAtomName
        uint32_t a = rd32(req + 4);
        const char *s = (a > 0 && a < srv->atom_count && srv->atoms[a]) ? srv->atoms[a] : "";
        size_t slen = strlen(s), plen = pad4(slen);
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, (uint32_t)(plen / 4));
        wr16(rep + 8, (uint16_t)slen);
        client_write(c, rep, 32);
        if (plen > 0) {
            uint8_t z[4] = {0};
            client_write(c, s, slen);
            if (plen > slen) client_write(c, z, plen - slen);
        }
        break;
    }
    case 18: { // ChangeProperty
        if (len < 24) break;
        uint8_t mode = req[1];
        X11Window *w = find_win(srv, rd32(req + 4));
        uint32_t atom = rd32(req + 8), type = rd32(req + 12);
        uint8_t fmt = req[16];
        uint32_t nitems = rd32(req + 20);
        size_t bpp = fmt == 32 ? 4 : (fmt == 16 ? 2 : 1);
        size_t dlen = (size_t)nitems * bpp;
        if (!w || 24u + dlen > len) break;
        X11Prop *prop = NULL;
        for (size_t i = 0; i < w->prop_count; ++i)
            if (w->props[i].atom == atom) { prop = &w->props[i]; break; }
        if (!prop && w->prop_count < X11_MAX_PROPS) {
            prop = &w->props[w->prop_count++];
            memset(prop, 0, sizeof(*prop));
            prop->atom = atom;
        }
        if (prop) {
            if (mode == 0 || !prop->data) { // Replace
                free(prop->data);
                prop->data = dlen ? malloc(dlen) : NULL;
                if (prop->data && dlen) memcpy(prop->data, req + 24, dlen);
                prop->len = prop->data ? dlen : 0;
                prop->type = type;
                prop->format = fmt;
            }
            update_window_title_from_prop(srv, w, atom, req + 24, dlen);
        }
        break;
    }
    case 19: { // DeleteProperty
        if (len < 12) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        uint32_t atom = rd32(req + 8);
        if (!w) break;
        for (size_t i = 0; i < w->prop_count; ++i) {
            if (w->props[i].atom == atom) {
                free(w->props[i].data);
                w->props[i] = w->props[--w->prop_count];
                break;
            }
        }
        break;
    }
    case 20: { // GetProperty
        if (len < 24) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        uint32_t atom = rd32(req + 8);
        uint32_t long_off = rd32(req + 16) * 4u;
        uint32_t long_len = rd32(req + 20) * 4u;
        X11Prop *prop = NULL;
        if (w) {
            for (size_t i = 0; i < w->prop_count; ++i)
                if (w->props[i].atom == atom) { prop = &w->props[i]; break; }
        }
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        if (!prop || long_off >= prop->len) {
            client_write(c, rep, 32);
            break;
        }
        size_t avail = prop->len - long_off;
        size_t take = avail < long_len ? avail : long_len;
        size_t plen = pad4(take);
        size_t bpp = prop->format == 32 ? 4 : (prop->format == 16 ? 2 : 1);
        rep[1] = prop->format;
        wr32(rep + 4, (uint32_t)(plen / 4));
        wr32(rep + 8, prop->type);
        wr32(rep + 12, (uint32_t)(avail - take));
        wr32(rep + 16, (uint32_t)(take / bpp));
        client_write(c, rep, 32);
        if (take > 0) client_write(c, prop->data + long_off, take);
        if (plen > take) { uint8_t z[4] = {0}; client_write(c, z, plen - take); }
        break;
    }
    case 21: { // ListProperties
        X11Window *w = find_win(srv, rd32(req + 4));
        uint16_t n = w ? (uint16_t)w->prop_count : 0;
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, n);
        wr16(rep + 8, n);
        client_write(c, rep, 32);
        for (uint16_t i = 0; i < n; ++i) { uint8_t b[4]; wr32(b, w->props[i].atom); client_write(c, b, 4); }
        break;
    }
    case 22: { // SetSelectionOwner
        if (len < 16) break;
        uint32_t owner = rd32(req + 4), sel = rd32(req + 8), ts = rd32(req + 12);
        int slot = -1;
        for (int i = 0; i < 16; ++i) {
            if (srv->selections[i].atom == sel) { slot = i; break; }
            if (slot < 0 && srv->selections[i].atom == 0) slot = i;
        }
        if (slot >= 0) {
            uint32_t old_owner = srv->selections[slot].owner;
            if (old_owner && old_owner != owner) {
                X11Window *ow = find_win(srv, old_owner);
                if (ow && ow->client_idx >= 0 && ow->client_idx < X11_MAX_CLIENTS) {
                    X11Client *oc = &srv->clients[ow->client_idx];
                    uint8_t ev[32] = {0};
                    ev[0] = 29; // SelectionClear
                    wr16(ev + 2, oc->seq);
                    wr32(ev + 4, ts);
                    wr32(ev + 8, old_owner);
                    wr32(ev + 12, sel);
                    client_send_event(oc, ev);
                }
            }
            srv->selections[slot].atom = owner ? sel : 0;
            srv->selections[slot].owner = owner;
            srv->selections[slot].time = ts;
        }
        break;
    }
    case 23: { // GetSelectionOwner
        uint32_t sel = len >= 8 ? rd32(req + 4) : 0;
        uint32_t owner = 0;
        for (int i = 0; i < 16; ++i)
            if (srv->selections[i].atom == sel) { owner = srv->selections[i].owner; break; }
        if (owner && !find_win(srv, owner)) owner = 0;
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 8, owner);
        client_write(c, rep, 32);
        break;
    }
    case 24: { // ConvertSelection
        if (len < 24) break;
        uint32_t requestor = rd32(req + 4), sel = rd32(req + 8), target = rd32(req + 12);
        uint32_t prop = rd32(req + 16), ts = rd32(req + 20);
        uint32_t owner = 0;
        for (int i = 0; i < 16; ++i)
            if (srv->selections[i].atom == sel) { owner = srv->selections[i].owner; break; }
        X11Window *ow = owner ? find_win(srv, owner) : NULL;
        if (ow && ow->client_idx >= 0 && ow->client_idx < X11_MAX_CLIENTS) {
            X11Client *oc = &srv->clients[ow->client_idx];
            uint8_t ev[32] = {0};
            ev[0] = 30; // SelectionRequest
            wr16(ev + 2, oc->seq);
            wr32(ev + 4, ts);
            wr32(ev + 8, owner);
            wr32(ev + 12, requestor);
            wr32(ev + 16, sel);
            wr32(ev + 20, target);
            wr32(ev + 24, prop);
            client_send_event(oc, ev);
        } else {
            uint8_t ev[32] = {0};
            ev[0] = 31; // SelectionNotify (property = None)
            wr16(ev + 2, c->seq);
            wr32(ev + 4, ts);
            wr32(ev + 8, requestor);
            wr32(ev + 12, sel);
            wr32(ev + 16, target);
            wr32(ev + 20, 0);
            client_send_event(c, ev);
        }
        break;
    }
    case 25: { // SendEvent
        if (len < 44) break;
        uint32_t dst_id = rd32(req + 4);
        X11Window *dw = NULL;
        if (dst_id == 0 /* PointerWindow */) dw = find_win(srv, srv->pointer_win);
        else if (dst_id == 1 /* InputFocus */) dw = find_win(srv, srv->focus_win);
        else dw = find_win(srv, dst_id);
        if (dw && dw->client_idx >= 0 && dw->client_idx < X11_MAX_CLIENTS) {
            X11Client *dc = &srv->clients[dw->client_idx];
            uint8_t ev[32];
            memcpy(ev, req + 12, 32);
            ev[0] |= 0x80u; // SendEvent bit
            wr16(ev + 2, dc->seq);
            client_send_event(dc, ev);
        }
        break;
    }
    case 26: case 31: { // GrabPointer / GrabKeyboard
        if (op == 26 && len >= 8) {
            uint32_t gw = rd32(req + 4);
            X11Window *w = find_win(srv, gw);
            if (w && w->used && w->mapped) srv->grab_win = gw;
        }
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = 0; // GrabSuccess
        wr16(rep + 2, c->seq);
        client_write(c, rep, 32);
        break;
    }
    case 27: { // UngrabPointer
        srv->grab_win = 0;
        break;
    }
    case 38: { // QueryPointer
        uint32_t qid = len >= 8 ? rd32(req + 4) : X11_ROOT_WIN;
        X11Window *qw = find_win(srv, qid);
        int qx = 0, qy = 0;
        if (qw) win_root_pos(srv, qw, &qx, &qy);
        uint32_t child = direct_child_toward(srv, qid, srv->pointer_win);
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = 1; // same_screen
        wr16(rep + 2, c->seq);
        wr32(rep + 8, X11_ROOT_WIN);
        wr32(rep + 12, child);
        wr16(rep + 16, (uint16_t)srv->pointer_root_x);
        wr16(rep + 18, (uint16_t)srv->pointer_root_y);
        wr16(rep + 20, (uint16_t)(int16_t)(srv->pointer_root_x - qx));
        wr16(rep + 22, (uint16_t)(int16_t)(srv->pointer_root_y - qy));
        wr16(rep + 24, srv->key_mods);
        client_write(c, rep, 32);
        break;
    }
    case 39: case 48: case 52: case 110: { // GetMotionEvents / QueryTextExtents / GetFontPath / ListHosts
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        client_write(c, rep, 32);
        break;
    }
    case 40: { // TranslateCoordinates
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = 1;
        wr16(rep + 2, c->seq);
        X11Window *sw = find_win(srv, rd32(req + 4));
        X11Window *dw = find_win(srv, rd32(req + 8));
        int16_t x = rds16(req + 12), y = rds16(req + 14);
        if (sw && dw) {
            int sx = 0, sy = 0, dx = 0, dy = 0;
            win_root_pos(srv, sw, &sx, &sy);
            win_root_pos(srv, dw, &dx, &dy);
            x = (int16_t)(x + sx - dx);
            y = (int16_t)(y + sy - dy);
        }
        wr16(rep + 12, (uint16_t)x);
        wr16(rep + 14, (uint16_t)y);
        client_write(c, rep, 32);
        break;
    }
    case 42: { // SetInputFocus
        if (len >= 12) srv->focus_win = rd32(req + 4);
        break;
    }
    case 43: { // GetInputFocus
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = 1; // PointerRoot
        wr16(rep + 2, c->seq);
        wr32(rep + 8, srv->focus_win ? srv->focus_win : X11_ROOT_WIN);
        client_write(c, rep, 32);
        break;
    }
    case 44: { // QueryKeymap
        uint8_t rep[40] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 2);
        client_write(c, rep, 40);
        break;
    }
    case 47: { // QueryFont (minimal fixed-metrics reply)
        uint8_t rep[60] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 7);
        wr16(rep + 40, 12); // font_ascent
        wr16(rep + 42, 4);  // font_descent
        client_write(c, rep, 60);
        break;
    }
    case 49: { // ListFonts
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        client_write(c, rep, 32);
        break;
    }
    case 53: { // CreatePixmap
        if (len < 16) break;
        uint8_t depth = req[1];
        uint32_t pid = rd32(req + 4);
        uint16_t w = rd16(req + 12), h = rd16(req + 14);
        for (int i = 0; i < X11_MAX_PIXMAPS; ++i) {
            if (!srv->pixmaps[i].used) {
                uint32_t *pix = (w && h) ? calloc((size_t)w * (size_t)h, sizeof(uint32_t)) : NULL;
                srv->pixmaps[i] = (X11Pixmap){.used = 1, .id = pid, .client_idx = cidx, .w = w, .h = h, .depth = depth, .pixels = pix};
                break;
            }
        }
        break;
    }
    case 54: { // FreePixmap
        X11Pixmap *pm = find_pixmap(srv, rd32(req + 4));
        if (pm) { free(pm->pixels); memset(pm, 0, sizeof(*pm)); }
        break;
    }
    case 55: { // CreateGC
        if (len < 16) break;
        uint32_t gid = rd32(req + 4), mask = rd32(req + 12);
        for (int i = 0; i < X11_MAX_GCS; ++i) {
            if (!srv->gcs[i].used) {
                srv->gcs[i] = (X11GC){.used = 1, .id = gid, .client_idx = cidx, .fg = 0xffffffffu, .bg = 0xff000000u};
                size_t voff = 16;
                for (int bit = 0; bit < 23 && voff + 4 <= len; ++bit) {
                    if (!(mask & (1u << bit))) continue;
                    uint32_t val = rd32(req + voff); voff += 4;
                    if (bit == 2) srv->gcs[i].fg = val | 0xff000000u;
                    else if (bit == 3) srv->gcs[i].bg = val | 0xff000000u;
                    else if (bit == 17) srv->gcs[i].clip_ox = (int16_t)val;
                    else if (bit == 18) srv->gcs[i].clip_oy = (int16_t)val;
                }
                break;
            }
        }
        break;
    }
    case 56: { // ChangeGC
        if (len < 12) break;
        X11GC *gc = find_gc(srv, rd32(req + 4));
        if (!gc) break;
        uint32_t mask = rd32(req + 8);
        size_t voff = 12;
        for (int bit = 0; bit < 23 && voff + 4 <= len; ++bit) {
            if (!(mask & (1u << bit))) continue;
            uint32_t val = rd32(req + voff); voff += 4;
            if (bit == 2) gc->fg = val | 0xff000000u;
            else if (bit == 3) gc->bg = val | 0xff000000u;
            else if (bit == 17) gc->clip_ox = (int16_t)val;
            else if (bit == 18) gc->clip_oy = (int16_t)val;
            else if (bit == 19 && val == 0) { // GCClipMask = None
                free(gc->clips);
                gc->clips = NULL;
                gc->clip_count = 0;
                gc->has_clip = 0;
            }
        }
        break;
    }
    case 59: { // SetClipRectangles
        if (len < 12) break;
        X11GC *gc = find_gc(srv, rd32(req + 4));
        if (!gc) break;
        gc->clip_ox = rds16(req + 8);
        gc->clip_oy = rds16(req + 10);
        size_t n = (len - 12) / 8;
        free(gc->clips);
        gc->clips = NULL;
        gc->clip_count = 0;
        gc->has_clip = 1; // n == 0 means empty clip region (clip everything)
        if (n > 0) {
            gc->clips = malloc(n * sizeof(X11Rect));
            if (gc->clips) {
                gc->clip_count = n;
                for (size_t i = 0; i < n; ++i) {
                    gc->clips[i].x = rds16(req + 12 + i * 8);
                    gc->clips[i].y = rds16(req + 12 + i * 8 + 2);
                    gc->clips[i].w = rd16(req + 12 + i * 8 + 4);
                    gc->clips[i].h = rd16(req + 12 + i * 8 + 6);
                }
            }
        }
        break;
    }
    case 60: { // FreeGC
        X11GC *gc = find_gc(srv, rd32(req + 4));
        if (gc) { free(gc->clips); memset(gc, 0, sizeof(*gc)); }
        break;
    }
    case 61: { // ClearArea
        if (len < 16) break;
        X11Window *w = find_win(srv, rd32(req + 4));
        if (!w) break;
        uint32_t *pix = ensure_win_pixels(w);
        if (pix) {
            int16_t rx = rds16(req + 8), ry = rds16(req + 10);
            uint16_t rw = rd16(req + 12), rh = rd16(req + 14);
            if (rw == 0) rw = w->w;
            if (rh == 0) rh = w->h;
            uint32_t fill = w->bg_pixel | 0xff000000u;
            int x0 = rx < 0 ? 0 : rx, y0 = ry < 0 ? 0 : ry;
            int x1 = rx + rw > w->w ? w->w : rx + rw;
            int y1 = ry + rh > w->h ? w->h : ry + rh;
            if (x0 < x1 && y0 < y1) {
                for (int ty = y0; ty < y1; ++ty) fill_row_u32(pix + (size_t)ty * w->w + x0, x1 - x0, fill);
                present_window_rect(srv, w, x0, y0, x1 - x0, y1 - y0);
            }
        }
        if (req[1]) send_expose(srv, w);
        break;
    }
    case 62: { // CopyArea
        if (len < 28) break;
        uint32_t src_id = rd32(req + 4), dst_id = rd32(req + 8);
        X11GC *gc = find_gc(srv, rd32(req + 12));
        if (gc && gc->has_clip && gc->clip_count == 0) break;
        int16_t sx = rds16(req + 16), sy = rds16(req + 18);
        int16_t dx = rds16(req + 20), dy = rds16(req + 22);
        uint16_t w = rd16(req + 24), h = rd16(req + 26);
        X11Window *sw = find_win(srv, src_id), *dw = find_win(srv, dst_id);
        X11Pixmap *spm = sw ? NULL : find_pixmap(srv, src_id);
        X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, dst_id);
        if (spm) pixmap_sync_shm_rows(srv, spm, sy, sy + h);
        if (dpm) pixmap_sync_shm_rows(srv, dpm, dy, dy + h);
        const uint32_t *spix = sw ? sw->pixels : (spm ? spm->pixels : NULL);
        uint32_t *dpix = dw ? ensure_win_pixels(dw) : (dpm ? dpm->pixels : NULL);
        int src_w = sw ? sw->w : (spm ? spm->w : 0), src_h = sw ? sw->h : (spm ? spm->h : 0);
        int dst_w = dw ? dw->w : (dpm ? dpm->w : 0), dst_h = dw ? dw->h : (dpm ? dpm->h : 0);
        if (spix && dpix) {
            int x0 = 0, y0 = 0, x1 = w, y1 = h;
            if (sx < 0 && -sx > x0) x0 = -sx;
            if (dx < 0 && -dx > x0) x0 = -dx;
            if (sy < 0 && -sy > y0) y0 = -sy;
            if (dy < 0 && -dy > y0) y0 = -dy;
            if (sx + x1 > src_w) x1 = src_w - sx;
            if (dx + x1 > dst_w) x1 = dst_w - dx;
            if (sy + y1 > src_h) y1 = src_h - sy;
            if (dy + y1 > dst_h) y1 = dst_h - dy;
            if (x0 < x1 && y0 < y1) {
                int span = x1 - x0;
                int rev = (spix == dpix && dy > sy);
                int has_clip = (gc && gc->has_clip);
                for (int k = 0; k < y1 - y0; ++k) {
                    int y = rev ? (y1 - 1 - k) : (y0 + k);
                    if (!has_clip) {
                        copy_row_u32(dpix + (size_t)(dy + y) * dst_w + (dx + x0),
                                     spix + (size_t)(sy + y) * src_w + (sx + x0), span, 0);
                    } else {
                        int ty = dy + y;
                        uint32_t *drow = dpix + (size_t)ty * dst_w + (dx + x0);
                        const uint32_t *srow = spix + (size_t)(sy + y) * src_w + (sx + x0);
                        int xrev = (spix == dpix && dy == sy && dx > sx);
                        for (int j = 0; j < span; ++j) {
                            int x = xrev ? (span - 1 - j) : j;
                            if (gc_in_clip(gc, dx + x0 + x, ty)) drow[x] = srow[x];
                        }
                    }
                }
                if (dw) present_window_rect(srv, dw, dx + x0, dy + y0, span, y1 - y0);
            }
        }
        break;
    }
    case 70: { // PolyFillRectangle
        if (len < 12) break;
        uint32_t drw = rd32(req + 4);
        X11GC *gc = find_gc(srv, rd32(req + 8));
        if (gc && gc->has_clip && gc->clip_count == 0) break;
        uint32_t col = gc ? gc->fg : 0xffffffffu;
        X11Window *dw = find_win(srv, drw);
        X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, drw);
        uint32_t *dpix = dw ? ensure_win_pixels(dw) : (dpm ? dpm->pixels : NULL);
        int dst_w = dw ? dw->w : (dpm ? dpm->w : 0), dst_h = dw ? dw->h : (dpm ? dpm->h : 0);
        if (!dpix) break;
        int has_clip = (gc && gc->has_clip);
        for (size_t off = 12; off + 8 <= len; off += 8) {
            int16_t rx = rds16(req + off), ry = rds16(req + off + 2);
            uint16_t rw = rd16(req + off + 4), rh = rd16(req + off + 6);
            int x0 = rx < 0 ? 0 : rx, y0 = ry < 0 ? 0 : ry;
            int x1 = rx + rw > dst_w ? dst_w : rx + rw;
            int y1 = ry + rh > dst_h ? dst_h : ry + rh;
            if (x0 >= x1 || y0 >= y1) continue;
            if (!has_clip) {
                for (int ty = y0; ty < y1; ++ty) fill_row_u32(dpix + (size_t)ty * dst_w + x0, x1 - x0, col);
            } else {
                for (int ty = y0; ty < y1; ++ty)
                    for (int tx = x0; tx < x1; ++tx)
                        if (gc_in_clip(gc, tx, ty)) dpix[(size_t)ty * dst_w + tx] = col;
            }
            if (dw) present_window_rect(srv, dw, x0, y0, x1 - x0, y1 - y0);
        }
        break;
    }
    case 72: { // PutImage
        if (len < 24) break;
        uint8_t fmt = req[1]; // 2 = ZPixmap
        uint32_t drw = rd32(req + 4);
        X11GC *gc = find_gc(srv, rd32(req + 8));
        if (gc && gc->has_clip && gc->clip_count == 0) break;
        uint16_t w = rd16(req + 12), h = rd16(req + 14);
        int16_t dx = rds16(req + 16), dy = rds16(req + 18);
        uint8_t depth = req[21];
        if (fmt != 2 || (depth != 8 && depth != 24 && depth != 32)) break;
        size_t stride = depth == 8 ? pad4((size_t)w) : (size_t)w * 4u;
        if (24u + stride * (size_t)h > len) break;
        X11Window *dw = find_win(srv, drw);
        X11Pixmap *dpm = dw ? NULL : find_pixmap(srv, drw);
        uint32_t *dpix = dw ? ensure_win_pixels(dw) : (dpm ? dpm->pixels : NULL);
        int dst_w = dw ? dw->w : (dpm ? dpm->w : 0), dst_h = dw ? dw->h : (dpm ? dpm->h : 0);
        if (!dpix) break;
        const uint8_t *raw = req + 24;
        int x0 = dx < 0 ? -dx : 0, y0 = dy < 0 ? -dy : 0;
        int x1 = dx + w > dst_w ? dst_w - dx : w;
        int y1 = dy + h > dst_h ? dst_h - dy : h;
        if (x0 < x1 && y0 < y1) {
            int span = x1 - x0;
            int has_clip = (gc && gc->has_clip);
            for (int y = y0; y < y1; ++y) {
                int ty = dy + y;
                uint32_t *drow = dpix + (size_t)ty * dst_w + (dx + x0);
                if (depth == 8) {
                    const uint8_t *srow = raw + (size_t)y * stride + x0;
                    for (int x = 0; x < span; ++x)
                        if (!has_clip || gc_in_clip(gc, dx + x0 + x, ty))
                            drow[x] = ((uint32_t)srow[x]) << 24;
                } else if (!has_clip) {
                    copy_row_u32(drow, ((const uint32_t *)raw) + (size_t)y * w + x0, span, depth == 24);
                } else {
                    const uint32_t *srow = ((const uint32_t *)raw) + (size_t)y * w + x0;
                    uint32_t or_a = depth == 24 ? 0xff000000u : 0u;
                    for (int x = 0; x < span; ++x)
                        if (gc_in_clip(gc, dx + x0 + x, ty)) drow[x] = srow[x] | or_a;
                }
            }
            if (dw) present_window_rect(srv, dw, dx + x0, dy + y0, span, y1 - y0);
        }
        break;
    }
    case 73: { // GetImage
        uint16_t w = rd16(req + 12), h = rd16(req + 14);
        size_t bytes = (size_t)w * (size_t)h * 4u;
        uint8_t rep[32] = {0};
        rep[0] = 1; rep[1] = 24;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, (uint32_t)(bytes / 4));
        wr32(rep + 8, X11_VIS_RGB24);
        client_write(c, rep, 32);
        uint8_t *z = calloc(1, bytes ? bytes : 4);
        if (z && bytes) client_write(c, z, bytes);
        free(z);
        break;
    }
    case 84: { // AllocColor
        uint16_t r = rd16(req + 8), g = rd16(req + 10), b = rd16(req + 12);
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr16(rep + 8, r); wr16(rep + 10, g); wr16(rep + 12, b);
        wr32(rep + 16, ((uint32_t)(r >> 8) << 16) | ((uint32_t)(g >> 8) << 8) | (uint32_t)(b >> 8));
        client_write(c, rep, 32);
        break;
    }
    case 83: { // ListInstalledColormaps
        uint8_t rep[36] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 1);
        wr16(rep + 8, 1);
        wr32(rep + 32, X11_DEF_CMAP);
        client_write(c, rep, 36);
        break;
    }
    case 85: case 92: { // AllocNamedColor / LookupColor
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        client_write(c, rep, 32);
        break;
    }
    case 91: { // QueryColors
        size_t n = len >= 8 ? (len - 8) / 4 : 0;
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, (uint32_t)(n * 2));
        wr16(rep + 8, (uint16_t)n);
        client_write(c, rep, 32);
        for (size_t i = 0; i < n; ++i) {
            uint32_t px = rd32(req + 8 + i * 4);
            uint8_t rgb[8] = {0};
            uint16_t r = (uint16_t)(((px >> 16) & 0xffu) * 257u);
            uint16_t g = (uint16_t)(((px >> 8) & 0xffu) * 257u);
            uint16_t b = (uint16_t)((px & 0xffu) * 257u);
            wr16(rgb + 0, r); wr16(rgb + 2, g); wr16(rgb + 4, b);
            client_write(c, rgb, 8);
        }
        break;
    }
    case 97: { // QueryBestSize
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        wr16(rep + 8, len >= 12 ? rd16(req + 8) : 32);
        wr16(rep + 10, len >= 12 ? rd16(req + 10) : 32);
        client_write(c, rep, 32);
        break;
    }
    case 98: { // QueryExtension
        if (len < 8) break;
        uint16_t nlen = rd16(req + 4);
        if (8u + nlen > len) break;
        const char *name = (const char *)(req + 8);
        uint8_t present = 0, major = 0, first_ev = 0, first_err = 0;
        if (nlen == 12 && memcmp(name, "BIG-REQUESTS", 12) == 0) { present = 1; major = EXT_BIGREQ; }
        else if (nlen == 23 && memcmp(name, "Generic Event Extension", 23) == 0) { present = 1; major = EXT_GE; }
        else if (nlen == 4 && memcmp(name, "SYNC", 4) == 0) { present = 1; major = EXT_SYNC; first_ev = 83; first_err = 134; }
        else if (nlen == 6 && memcmp(name, "XFIXES", 6) == 0) { present = 1; major = EXT_XFIXES; first_ev = 87; first_err = 140; }
        else if (nlen == 6 && memcmp(name, "RENDER", 6) == 0) { present = 1; major = EXT_RENDER; first_err = 142; }
        else if (nlen == 5 && memcmp(name, "RANDR", 5) == 0) { present = 1; major = EXT_RANDR; first_ev = EXT_RANDR_EVT; first_err = 147; }
        else if (nlen == 7 && memcmp(name, "MIT-SHM", 7) == 0) { present = 1; major = EXT_SHM; first_ev = EXT_SHM_EVT; first_err = 128; }
        else if (nlen == 8 && memcmp(name, "VMIA-GPU", 8) == 0) { present = 1; major = EXT_VMIA_GPU; }
        else if (nlen == 12 && memcmp(name, "VMIA-WEBVIEW", 12) == 0) { present = 1; major = EXT_VMIA_WEBVIEW; }
        uint8_t rep[32] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        rep[8] = present;
        rep[9] = major;
        rep[10] = first_ev;
        rep[11] = first_err;
        client_write(c, rep, 32);
        break;
    }
    case 99: { // ListExtensions
        static const char *const exts[] = {"BIG-REQUESTS", "Generic Event Extension", "SYNC", "XFIXES", "RENDER", "RANDR", "MIT-SHM"};
        uint8_t body[256];
        size_t pos = 0;
        for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); ++i) {
            size_t el = strlen(exts[i]);
            body[pos++] = (uint8_t)el;
            memcpy(body + pos, exts[i], el);
            pos += el;
        }
        size_t plen = pad4(pos);
        memset(body + pos, 0, plen - pos);
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = (uint8_t)(sizeof(exts) / sizeof(exts[0]));
        wr16(rep + 2, c->seq);
        wr32(rep + 4, (uint32_t)(plen / 4));
        client_write(c, rep, 32);
        client_write(c, body, plen);
        break;
    }
    case 101: { // GetKeyboardMapping
        uint8_t first = req[4], count = req[5];
        uint8_t rep[32] = {0};
        rep[0] = 1;
        rep[1] = 2; // keysyms_per_keycode
        wr16(rep + 2, c->seq);
        wr32(rep + 4, (uint32_t)count * 2u);
        client_write(c, rep, 32);
        // Standard evdev (+8) US QWERTY keysym map
        static const struct { uint8_t kc; uint32_t lo, hi; } kmap[] = {
            {9, 0xff1b, 0xff1b}, {10, '1', '!'}, {11, '2', '@'}, {12, '3', '#'}, {13, '4', '$'},
            {14, '5', '%'}, {15, '6', '^'}, {16, '7', '&'}, {17, '8', '*'}, {18, '9', '('},
            {19, '0', ')'}, {20, '-', '_'}, {21, '=', '+'}, {22, 0xff08, 0xff08}, {23, 0xff09, 0xfe20},
            {24, 'q', 'Q'}, {25, 'w', 'W'}, {26, 'e', 'E'}, {27, 'r', 'R'}, {28, 't', 'T'},
            {29, 'y', 'Y'}, {30, 'u', 'U'}, {31, 'i', 'I'}, {32, 'o', 'O'}, {33, 'p', 'P'},
            {34, '[', '{'}, {35, ']', '}'}, {36, 0xff0d, 0xff0d}, {37, 0xffe3, 0xffe3},
            {38, 'a', 'A'}, {39, 's', 'S'}, {40, 'd', 'D'}, {41, 'f', 'F'}, {42, 'g', 'G'},
            {43, 'h', 'H'}, {44, 'j', 'J'}, {45, 'k', 'K'}, {46, 'l', 'L'}, {47, ';', ':'},
            {48, '\'', '"'}, {49, '`', '~'}, {50, 0xffe1, 0xffe1}, {51, '\\', '|'},
            {52, 'z', 'Z'}, {53, 'x', 'X'}, {54, 'c', 'C'}, {55, 'v', 'V'}, {56, 'b', 'B'},
            {57, 'n', 'N'}, {58, 'm', 'M'}, {59, ',', '<'}, {60, '.', '>'}, {61, '/', '?'},
            {62, 0xffe2, 0xffe2}, {64, 0xffe9, 0xffe9}, {65, ' ', ' '}, {111, 0xff52, 0xff52},
            {113, 0xff51, 0xff51}, {114, 0xff53, 0xff53}, {116, 0xff54, 0xff54}, {119, 0xffff, 0xffff},
        };
        uint32_t *syms = calloc((size_t)count * 2u, sizeof(uint32_t));
        if (syms) {
            for (size_t i = 0; i < sizeof(kmap) / sizeof(kmap[0]); ++i) {
                if (kmap[i].kc >= first && kmap[i].kc < (uint32_t)first + count) {
                    size_t idx = (size_t)(kmap[i].kc - first) * 2u;
                    syms[idx] = kmap[i].lo;
                    syms[idx + 1] = kmap[i].hi;
                }
            }
            client_write(c, syms, (size_t)count * 8u);
            free(syms);
        }
        break;
    }
    case 103: case 106: case 108: { // GetKeyboardControl / GetPointerControl / GetScreenSaver
        uint8_t rep[64] = {0};
        rep[0] = 1;
        wr16(rep + 2, c->seq);
        if (op == 103) { wr32(rep + 4, 5); client_write(c, rep, 52); }
        else client_write(c, rep, 32);
        break;
    }
    case 117: { // GetPointerMapping
        uint8_t rep[36] = {0};
        rep[0] = 1; rep[1] = 3;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 1);
        rep[32] = 1; rep[33] = 2; rep[34] = 3;
        client_write(c, rep, 36);
        break;
    }
    case 119: { // GetModifierMapping
        uint8_t rep[32 + 16] = {0};
        rep[0] = 1; rep[1] = 2;
        wr16(rep + 2, c->seq);
        wr32(rep + 4, 4);
        client_write(c, rep, 48);
        break;
    }
    case EXT_BIGREQ: handle_bigreq(c, req); break;
    case EXT_GE:     handle_ge(c, req); break;
    case EXT_SYNC:   handle_sync(c, req); break;
    case EXT_XFIXES: handle_xfixes(c, req); break;
    case EXT_RENDER: handle_render(srv, c, cidx, req, len); break;
    case EXT_RANDR:    handle_randr(srv, c, req); break;
    case EXT_SHM:      handle_shm(srv, c, cidx, req, len); break;
    case EXT_VMIA_GPU: handle_vmia_gpu(srv, c, req, len); break;
    case EXT_VMIA_WEBVIEW: handle_vmia_webview(srv, cidx, req, len); break;
    default:
        // Log unexpected requests that might expect a reply (exclude known no-reply core requests).
        switch (op) {
        case 5: case 6: case 13: case 22: case 24: case 25: case 27: case 28: case 29: case 30:
        case 32: case 33: case 34: case 35: case 36: case 37: case 41: case 45: case 46: case 57:
        case 58: case 59: case 63: case 64: case 65: case 66: case 67: case 68: case 69: case 71:
        case 74: case 75: case 76: case 77: case 78: case 79: case 80: case 81: case 82: case 88:
        case 89: case 90: case 93: case 94: case 95: case 96: case 102: case 104: case 105: case 107:
        case 115: case 127:
            break;
        default:
            fprintf(stderr, "[x11] unhandled op=%u minor=%u len=%zu\n", op, req[1], len);
            break;
        }
        break;
    }
}

// ── Client Lifecycle & Dispatch ──────────────────────────────────────────────

static void close_client(X11Server *srv, int idx) {
    X11Client *c = &srv->clients[idx];
    if (!c->used) return;
    if (srv->webview_client == idx) srv->webview_client = -1;
    for (int i = 0; i < X11_MAX_WINDOWS; ++i)
        if (srv->windows[i].used && srv->windows[i].client_idx == idx && srv->windows[i].id != X11_ROOT_WIN)
            free_window_slot(srv, &srv->windows[i]);
    for (int i = 0; i < X11_MAX_PIXMAPS; ++i)
        if (srv->pixmaps[i].used && srv->pixmaps[i].client_idx == idx) {
            free(srv->pixmaps[i].pixels);
            memset(&srv->pixmaps[i], 0, sizeof(srv->pixmaps[i]));
        }
    for (int i = 0; i < X11_MAX_GCS; ++i)
        if (srv->gcs[i].used && srv->gcs[i].client_idx == idx) {
            free(srv->gcs[i].clips);
            memset(&srv->gcs[i], 0, sizeof(srv->gcs[i]));
        }
    for (int i = 0; i < X11_MAX_PICTS; ++i)
        if (srv->picts[i].used && srv->picts[i].client_idx == idx) {
            free(srv->picts[i].clips);
            memset(&srv->picts[i], 0, sizeof(srv->picts[i]));
        }
    for (int i = 0; i < 16; ++i)
        if (srv->selections[i].owner && !find_win(srv, srv->selections[i].owner)) {
            srv->selections[i].atom = 0;
            srv->selections[i].owner = 0;
        }
    for (int i = 0; i < X11_MAX_GLYPHSETS; ++i)
        if (srv->glyphsets[i].used && srv->glyphsets[i].client_idx == idx) free_glyphset(&srv->glyphsets[i]);
    for (int i = 0; i < X11_MAX_SHMS; ++i)
        if (srv->shms[i].used && srv->shms[i].client_idx == idx) {
            if (srv->shms[i].view && srv->io.unmap_fd) srv->io.unmap_fd(srv->io.ctx, srv->shms[i].view, srv->shms[i].size);
            if (srv->shms[i].fd >= 0 && srv->io.close) srv->io.close(srv->io.ctx, srv->shms[i].fd);
            memset(&srv->shms[i], 0, sizeof(srv->shms[i]));
        }
    for (size_t i = 0; i < c->in_fd_count; ++i)
        if (srv->io.close) srv->io.close(srv->io.ctx, c->in_fds[i]);
    if (c->conn >= 0 && srv->io.close) srv->io.close(srv->io.ctx, c->conn);
    free(c->in_buf);
    free(c->out_buf);
    memset(c, 0, sizeof(*c));
}

static int process_client_input(X11Server *srv, int idx) {
    X11Client *c = &srv->clients[idx];
    int did = 0;
    size_t pos = 0;
    while (!c->dead) {
        size_t avail = c->in_len - pos;
        if (!c->setup_done) {
            if (avail < 12) break;
            uint16_t auth_name = rd16(c->in_buf + pos + 6);
            uint16_t auth_data = rd16(c->in_buf + pos + 8);
            size_t total = 12u + pad4(auth_name) + pad4(auth_data);
            if (avail < total) break;
            c->setup_done = 1;
            pos += total;
            send_setup_reply(srv, c);
            did = 1;
            continue;
        }
        if (avail < 4) break;
        const uint8_t *cur = c->in_buf + pos;
        uint16_t raw_len = rd16(cur + 2);
        size_t req_len = (size_t)raw_len * 4u;
        size_t hdr_skip = 0;
        if (raw_len == 0) {
            // BIG-REQUESTS: 32-bit length at bytes 4..7 (includes the extra 4-byte length word)
            if (avail < 8) break;
            uint32_t big_words = rd32(cur + 4);
            if (big_words < 2 || big_words > 0x00400000u) { c->dead = 1; break; }
            req_len = (size_t)big_words * 4u;
            hdr_skip = 4;
        }
        if (req_len < 4 || avail < req_len) break;
        if (hdr_skip) {
            // Compact out the 4-byte extended length word so normal offsets apply
            uint8_t *compact = malloc(req_len - 4);
            if (!compact) { c->dead = 1; break; }
            memcpy(compact, cur, 4);
            memcpy(compact + 4, cur + 8, req_len - 8);
            handle_request(srv, c, idx, compact, req_len - 4);
            free(compact);
        } else {
            handle_request(srv, c, idx, cur, req_len);
        }
        pos += req_len;
        did = 1;
    }
    if (pos > 0) {
        if (pos < c->in_len) memmove(c->in_buf, c->in_buf + pos, c->in_len - pos);
        c->in_len -= pos;
    }
    return did;
}

// ── Host Display Callbacks ───────────────────────────────────────────────────

// Walk mapped descendants of `root` to find the deepest child window containing (lx, ly).
static X11Window *hit_test_window(X11Server *srv, X11Window *root, int *lx, int *ly) {
    X11Window *cur = root;
    for (int depth = 0; depth < 16; ++depth) {
        X11Window *hit = NULL;
        int guard = 0;
        for (int16_t ci = cur->first_child; ci >= 0 && ci < X11_MAX_WINDOWS && guard++ < X11_MAX_WINDOWS;
             ci = srv->windows[ci].next_sibling) {
            X11Window *ch = &srv->windows[ci];
            if (!ch->used || !ch->mapped) continue;
            if (*lx >= ch->x && *lx < ch->x + ch->w && *ly >= ch->y && *ly < ch->y + ch->h) {
                if (!hit || ch->z_order >= hit->z_order) hit = ch;
            }
        }
        if (!hit) break;
        *lx -= hit->x;
        *ly -= hit->y;
        cur = hit;
    }
    return cur;
}

// Bubble from `leaf` up to `stop` until a window selects `mask` (or falls back to `leaf`).
static X11Window *resolve_event_target(X11Server *srv, X11Window *leaf, X11Window *stop, uint32_t mask,
                                       int *ex, int *ey, uint32_t *out_child) {
    X11Window *cur = leaf;
    uint32_t child_id = 0;
    int cx = *ex, cy = *ey;
    for (int depth = 0; depth < 16 && cur; ++depth) {
        if ((cur->event_mask & mask) || cur == stop) {
            *ex = cx;
            *ey = cy;
            if (out_child) *out_child = child_id;
            return cur;
        }
        child_id = cur->id;
        cx += cur->x;
        cy += cur->y;
        cur = find_win(srv, cur->parent_id);
    }
    if (out_child) *out_child = 0;
    return leaf;
}

static void flush_client_now(X11Server *srv, X11Client *c) {
    if (!srv->io.send || !c || !c->used || c->dead || c->out_len == 0) return;
    while (c->out_len > 0) {
        int64_t n = srv->io.send(srv->io.ctx, c->conn, c->out_buf, c->out_len);
        if (n > 0) {
            if ((size_t)n < c->out_len) memmove(c->out_buf, c->out_buf + n, c->out_len - (size_t)n);
            c->out_len -= (size_t)n;
        } else {
            if (n != X11_IO_AGAIN) c->dead = 1;
            break;
        }
    }
}

static void send_crossing(X11Server *srv, X11Window *w, uint8_t type, int root_x, int root_y,
                          int ex, int ey, uint32_t time_ms) {
    if (!w || w->client_idx < 0 || w->client_idx >= X11_MAX_CLIENTS) return;
    X11Client *c = &srv->clients[w->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = type; // 7=EnterNotify, 8=LeaveNotify
    ev[1] = 0;    // NotifyAncestor
    wr16(ev + 2, c->seq);
    wr32(ev + 4, time_ms);
    wr32(ev + 8, X11_ROOT_WIN);
    wr32(ev + 12, w->id);
    wr16(ev + 20, (uint16_t)(int16_t)root_x);
    wr16(ev + 22, (uint16_t)(int16_t)root_y);
    wr16(ev + 24, (uint16_t)(int16_t)ex);
    wr16(ev + 26, (uint16_t)(int16_t)ey);
    wr16(ev + 28, srv->key_mods);
    ev[30] = 0; // NotifyNormal
    ev[31] = 3; // focus | same-screen
    client_send_event(c, ev);
}

static void cb_pointer_motion(void *ctx, uint32_t win_id, double x, double y, uint32_t time_ms) {
    X11Server *srv = ctx;
    X11Window *host = find_win_by_host_id(srv, win_id);
    if (!host) return;
    srv->pointer_x = (int16_t)x;
    srv->pointer_y = (int16_t)y;
    int hx = 0, hy = 0;
    win_root_pos(srv, host, &hx, &hy);
    int root_x = hx + (int)x, root_y = hy + (int)y;
    srv->pointer_root_x = (int16_t)root_x;
    srv->pointer_root_y = (int16_t)root_y;
    int lx = (int)x, ly = (int)y;
    uint32_t child_id = 0;
    X11Window *dst = NULL;
    uint32_t active_grab = srv->drag_win ? srv->drag_win : srv->grab_win;
    if (active_grab) {
        X11Window *gw = find_win(srv, active_grab);
        if (gw && gw->used && gw->mapped) {
            int gx = 0, gy = 0;
            win_root_pos(srv, gw, &gx, &gy);
            lx = root_x - gx;
            ly = root_y - gy;
            dst = gw;
        } else {
            if (srv->drag_win == active_grab) srv->drag_win = 0;
            if (srv->grab_win == active_grab) srv->grab_win = 0;
        }
    }
    if (!dst) {
        X11Window *leaf = hit_test_window(srv, host, &lx, &ly);
        if (leaf->id != srv->pointer_win) {
            X11Window *old = find_win(srv, srv->pointer_win);
            if (old && old->id != X11_ROOT_WIN) send_crossing(srv, old, 8, root_x, root_y, 0, 0, time_ms);
            srv->pointer_win = leaf->id;
            send_crossing(srv, leaf, 7, root_x, root_y, lx, ly, time_ms);
        }
        dst = resolve_event_target(srv, leaf, host, (1u << 6) | (1u << 7) | (1u << 8) | (1u << 13),
                                   &lx, &ly, &child_id);
    }
    X11Client *c = &srv->clients[dst->client_idx];
    // Coalesce consecutive MotionNotify events queued for the same window to avoid pointer drag lag.
    if (c && c->used && !c->dead && c->out_len >= 32) {
        uint8_t *tail = c->out_buf + (c->out_len - 32);
        if (tail[0] == 6 && rd32(tail + 12) == dst->id) {
            wr32(tail + 4, time_ms);
            wr32(tail + 16, child_id);
            wr16(tail + 20, (uint16_t)(int16_t)root_x);
            wr16(tail + 22, (uint16_t)(int16_t)root_y);
            wr16(tail + 24, (uint16_t)(int16_t)lx);
            wr16(tail + 26, (uint16_t)(int16_t)ly);
            wr16(tail + 28, srv->key_mods);
            flush_client_now(srv, c);
            return;
        }
    }
    uint8_t ev[32] = {0};
    ev[0] = 6; // MotionNotify
    wr16(ev + 2, c->seq);
    wr32(ev + 4, time_ms);
    wr32(ev + 8, X11_ROOT_WIN);
    wr32(ev + 12, dst->id);
    wr32(ev + 16, child_id);
    wr16(ev + 20, (uint16_t)(int16_t)root_x);
    wr16(ev + 22, (uint16_t)(int16_t)root_y);
    wr16(ev + 24, (uint16_t)(int16_t)lx);
    wr16(ev + 26, (uint16_t)(int16_t)ly);
    wr16(ev + 28, srv->key_mods);
    ev[30] = 1;
    client_send_event(c, ev);
    flush_client_now(srv, c);
}

static void cb_pointer_button(void *ctx, uint32_t win_id, uint32_t linux_btn, uint32_t pressed, uint32_t time_ms) {
    X11Server *srv = ctx;
    X11Window *host = find_win_by_host_id(srv, win_id);
    if (!host) return;
    uint8_t xbtn = linux_btn == DISPLAY_BTN_LEFT ? 1 : (linux_btn == DISPLAY_BTN_MIDDLE ? 2 : 3);
    int hx = 0, hy = 0;
    win_root_pos(srv, host, &hx, &hy);
    int root_x = hx + srv->pointer_x, root_y = hy + srv->pointer_y;
    int lx = srv->pointer_x, ly = srv->pointer_y;
    uint32_t mask = pressed ? (1u << 2) : (1u << 3);
    uint32_t child_id = 0;
    X11Window *dst = NULL;
    uint32_t active_grab = srv->drag_win ? srv->drag_win : srv->grab_win;
    if (active_grab) {
        X11Window *gw = find_win(srv, active_grab);
        if (gw && gw->used && gw->mapped) {
            int gx = 0, gy = 0;
            win_root_pos(srv, gw, &gx, &gy);
            lx = root_x - gx;
            ly = root_y - gy;
            dst = gw;
        }
    }
    if (!dst) {
        X11Window *leaf = hit_test_window(srv, host, &lx, &ly);
        dst = resolve_event_target(srv, leaf, host, mask, &lx, &ly, &child_id);
    }
    uint16_t bmask = (uint16_t)(0x100u << (xbtn - 1u));
    uint16_t ev_state = srv->key_mods;
    if (pressed) {
        if ((srv->key_mods & 0x1f00u) == 0) srv->drag_win = dst->id;
        srv->key_mods |= bmask;
    } else {
        srv->key_mods &= (uint16_t)~bmask;
        if ((srv->key_mods & 0x1f00u) == 0) srv->drag_win = 0;
    }
    X11Client *c = &srv->clients[dst->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = pressed ? 4 : 5; // ButtonPress / ButtonRelease
    ev[1] = xbtn;
    wr16(ev + 2, c->seq);
    wr32(ev + 4, time_ms);
    wr32(ev + 8, X11_ROOT_WIN);
    wr32(ev + 12, dst->id);
    wr32(ev + 16, child_id);
    wr16(ev + 20, (uint16_t)(int16_t)root_x);
    wr16(ev + 22, (uint16_t)(int16_t)root_y);
    wr16(ev + 24, (uint16_t)(int16_t)lx);
    wr16(ev + 26, (uint16_t)(int16_t)ly);
    wr16(ev + 28, ev_state);
    ev[30] = 1;
    client_send_event(c, ev);
    flush_client_now(srv, c);
}

static void cb_pointer_axis(void *ctx, uint32_t win_id, uint32_t axis, double value, uint32_t time_ms) {
    X11Server *srv = ctx;
    X11Window *host = find_win_by_host_id(srv, win_id);
    if (!host || value == 0.0) return;
    uint8_t xbtn = axis == DISPLAY_AXIS_VERTICAL ? (value < 0 ? 4 : 5) : (value < 0 ? 6 : 7);
    int hx = 0, hy = 0;
    win_root_pos(srv, host, &hx, &hy);
    int root_x = hx + srv->pointer_x, root_y = hy + srv->pointer_y;
    int lx = srv->pointer_x, ly = srv->pointer_y;
    X11Window *leaf = hit_test_window(srv, host, &lx, &ly);
    uint32_t child_id = 0;
    X11Window *dst = resolve_event_target(srv, leaf, host, (1u << 2), &lx, &ly, &child_id);
    X11Client *c = &srv->clients[dst->client_idx];
    for (int p = 1; p >= 0; --p) {
        uint8_t ev[32] = {0};
        ev[0] = p ? 4 : 5;
        ev[1] = xbtn;
        wr16(ev + 2, c->seq);
        wr32(ev + 4, time_ms);
        wr32(ev + 8, X11_ROOT_WIN);
        wr32(ev + 12, dst->id);
        wr32(ev + 16, child_id);
        wr16(ev + 20, (uint16_t)(int16_t)root_x);
        wr16(ev + 22, (uint16_t)(int16_t)root_y);
        wr16(ev + 24, (uint16_t)(int16_t)lx);
        wr16(ev + 26, (uint16_t)(int16_t)ly);
        wr16(ev + 28, srv->key_mods);
        ev[30] = 1;
        client_send_event(c, ev);
    }
    flush_client_now(srv, c);
}

static void cb_scroll_precise(void *ctx, uint32_t win_id, double dx, double dy, uint32_t phase,
                              uint32_t momentum_phase, int is_precise, uint32_t time_ms) {
    (void)momentum_phase;
    X11Server *srv = ctx;
    if (!is_precise) {
        if (dy != 0.0) cb_pointer_axis(ctx, win_id, DISPLAY_AXIS_VERTICAL, dy, time_ms);
        if (dx != 0.0) cb_pointer_axis(ctx, win_id, DISPLAY_AXIS_HORIZONTAL, dx, time_ms);
        return;
    }
    if (phase == 1) srv->scroll_acc_x = srv->scroll_acc_y = 0.0;
    const double step = 15.0;
    srv->scroll_acc_y += dy;
    srv->scroll_acc_x += dx;
    int ticks_y = (int)(srv->scroll_acc_y / step);
    if (ticks_y != 0) {
        srv->scroll_acc_y -= (double)ticks_y * step;
        int n = ticks_y < 0 ? -ticks_y : ticks_y;
        if (n > 8) n = 8;
        for (int i = 0; i < n; ++i)
            cb_pointer_axis(ctx, win_id, DISPLAY_AXIS_VERTICAL, ticks_y < 0 ? -step : step, time_ms);
    }
    int ticks_x = (int)(srv->scroll_acc_x / step);
    if (ticks_x != 0) {
        srv->scroll_acc_x -= (double)ticks_x * step;
        int n = ticks_x < 0 ? -ticks_x : ticks_x;
        if (n > 8) n = 8;
        for (int i = 0; i < n; ++i)
            cb_pointer_axis(ctx, win_id, DISPLAY_AXIS_HORIZONTAL, ticks_x < 0 ? -step : step, time_ms);
    }
}

static void cb_key(void *ctx, uint32_t win_id, uint32_t linux_keycode, uint32_t pressed,
                   uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t time_ms) {
    (void)mods_latched;
    X11Server *srv = ctx;
    X11Window *w = find_win_by_host_id(srv, win_id);
    if (!w) return;
    if (srv->focus_win && srv->focus_win != X11_ROOT_WIN) {
        X11Window *fw = find_win(srv, srv->focus_win);
        if (fw && fw->used && fw->mapped) w = fw;
    }
    srv->key_mods = (uint16_t)((srv->key_mods & 0xff00u) | ((mods_depressed | mods_locked) & 0xffu));
    X11Client *c = &srv->clients[w->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = pressed ? 2 : 3; // KeyPress / KeyRelease
    ev[1] = (uint8_t)(linux_keycode + 8u);
    wr16(ev + 2, c->seq);
    wr32(ev + 4, time_ms);
    wr32(ev + 8, X11_ROOT_WIN);
    wr32(ev + 12, w->id);
    wr16(ev + 24, (uint16_t)srv->pointer_x);
    wr16(ev + 26, (uint16_t)srv->pointer_y);
    wr16(ev + 28, srv->key_mods);
    ev[30] = 1;
    client_send_event(c, ev);
    flush_client_now(srv, c);
}

static void cb_focus(void *ctx, uint32_t win_id, int focused) {
    X11Server *srv = ctx;
    X11Window *w = find_win_by_host_id(srv, win_id);
    if (!w) return;
    srv->focus_win = focused ? w->id : X11_ROOT_WIN;
    X11Client *c = &srv->clients[w->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = focused ? 9 : 10; // FocusIn / FocusOut
    ev[1] = 3; // NotifyNonlinear
    wr16(ev + 2, c->seq);
    wr32(ev + 4, w->id);
    client_send_event(c, ev);
    flush_client_now(srv, c);
}

static void cb_configure(void *ctx, uint32_t win_id, int32_t width, int32_t height, int maximized, int resizing) {
    (void)maximized; (void)resizing;
    X11Server *srv = ctx;
    X11Window *w = find_win_by_host_id(srv, win_id);
    if (!w || width <= 0 || height <= 0) return;
    w->w = (uint16_t)width;
    w->h = (uint16_t)height;
    send_configure_notify(srv, w);
    send_expose(srv, w);
    if (w->client_idx >= 0 && w->client_idx < X11_MAX_CLIENTS)
        flush_client_now(srv, &srv->clients[w->client_idx]);
}

static void cb_webview_event(void *ctx, const char *json, size_t len) {
    X11Server *srv = ctx;
    if (!json || len == 0 || srv->webview_client < 0 || srv->webview_client >= X11_MAX_CLIENTS) return;
    X11Client *c = &srv->clients[srv->webview_client];
    if (!c->used || c->dead) return;
    uint8_t hdr[8];
    wr32(hdr + 0, 0x57564556u); // "WVEV" magic
    wr32(hdr + 4, (uint32_t)len);
    client_write(c, hdr, 8);
    client_write(c, json, len);
    flush_client_now(srv, c);
}

static void cb_close(void *ctx, uint32_t win_id) {
    X11Server *srv = ctx;
    X11Window *w = find_win_by_host_id(srv, win_id);
    if (!w) return;
    X11Client *c = &srv->clients[w->client_idx];
    uint8_t ev[32] = {0};
    ev[0] = 33; // ClientMessage
    ev[1] = 32; // format
    wr16(ev + 2, c->seq);
    wr32(ev + 4, w->id);
    wr32(ev + 8, srv->a_wm_protocols);
    wr32(ev + 12, srv->a_wm_delete_window);
    wr32(ev + 16, now_ms(srv));
    client_send_event(c, ev);
    flush_client_now(srv, c);
}

// ── Public API ───────────────────────────────────────────────────────────────

X11Server *x11_server_create(const HostDisplayHal *hal, const X11Io *io, const X11Options *options) {
    if (!hal || !io) return NULL;
    X11Server *srv = calloc(1, sizeof(*srv));
    if (!srv) return NULL;
    srv->hal = *hal;
    srv->io = *io;
    if (options) srv->opt = *options;
    srv->screen_w = 1280;
    srv->screen_h = 800;
    if (hal->get_screen_size) hal->get_screen_size(hal->ctx, &srv->screen_w, &srv->screen_h);

    // Pre-populate standard X11 atoms 1..68
    srv->atom_count = 1;
    for (size_t i = 1; i < sizeof(kPredefinedAtoms) / sizeof(kPredefinedAtoms[0]); ++i)
        intern_cstr(srv, kPredefinedAtoms[i]);
    srv->a_string = 31;
    srv->a_wm_name = 39;
    srv->a_net_wm_name = intern_cstr(srv, "_NET_WM_NAME");
    srv->a_utf8_string = intern_cstr(srv, "UTF8_STRING");
    srv->a_wm_protocols = intern_cstr(srv, "WM_PROTOCOLS");
    srv->a_wm_delete_window = intern_cstr(srv, "WM_DELETE_WINDOW");
    srv->a_net_supported = intern_cstr(srv, "_NET_SUPPORTED");
    srv->a_net_active_window = intern_cstr(srv, "_NET_ACTIVE_WINDOW");
    srv->a_clipboard = intern_cstr(srv, "CLIPBOARD");
    srv->a_targets = intern_cstr(srv, "TARGETS");

    // Root window (id = 1)
    srv->windows[0] = (X11Window){
        .used = 1, .id = X11_ROOT_WIN, .parent_id = 0, .client_idx = -1,
        .w = (uint16_t)srv->screen_w, .h = (uint16_t)srv->screen_h,
        .depth = 24, .cls = 1, .visual = X11_VIS_RGB24, .mapped = 1,
        .first_child = -1, .next_sibling = -1,
    };
    srv->win_hi = 1;
    srv->focus_win = X11_ROOT_WIN;
    srv->pointer_win = X11_ROOT_WIN;
    srv->webview_client = -1;
    return srv;
}

void x11_server_destroy(X11Server *srv) {
    if (!srv) return;
    for (int i = 0; i < X11_MAX_CLIENTS; ++i) close_client(srv, i);
    for (int i = 0; i < X11_MAX_WINDOWS; ++i) free_window_slot(srv, &srv->windows[i]);
    for (int i = 0; i < X11_MAX_WEBVIEWS; ++i) wv_free_slot(&srv->webviews[i]);
    free(srv->wv_global_ua_json);
    srv->wv_global_ua_json = NULL;
    for (uint32_t i = 1; i < srv->atom_count; ++i) free(srv->atoms[i]);
    free(srv);
}

int x11_server_add_client(X11Server *srv, int64_t conn) {
    if (!srv) return -1;
    for (int i = 0; i < X11_MAX_CLIENTS; ++i) {
        if (!srv->clients[i].used) {
            srv->clients[i] = (X11Client){
                .used = 1, .conn = conn,
                .id_base = (uint32_t)(i + 1) << 21,
                .id_mask = 0x001fffffu,
            };
            return 0;
        }
    }
    return -1;
}

int x11_server_dispatch(X11Server *srv, int *moved) {
    if (moved) *moved = 0;
    if (!srv) return -1;
    int any = 0;
    uint8_t tmp[16384];
    for (int i = 0; i < X11_MAX_CLIENTS; ++i) {
        X11Client *c = &srv->clients[i];
        if (!c->used) continue;
        // Read incoming bytes + fds
        for (;;) {
            int64_t fds[X11_MAX_FDS];
            size_t nfds = 0;
            int64_t r = srv->io.receive(srv->io.ctx, c->conn, tmp, sizeof(tmp), fds, X11_MAX_FDS, &nfds);
            for (size_t k = 0; k < nfds; ++k) {
                if (c->in_fd_count < X11_MAX_FDS) c->in_fds[c->in_fd_count++] = fds[k];
                else if (srv->io.close) srv->io.close(srv->io.ctx, fds[k]);
            }
            if (r == X11_IO_AGAIN) break;
            if (r <= 0) { c->dead = 1; break; }
            if (c->in_len + (size_t)r > c->in_cap) {
                size_t ncap = c->in_cap ? c->in_cap * 2 : 32768;
                while (ncap < c->in_len + (size_t)r) ncap *= 2;
                uint8_t *nb = realloc(c->in_buf, ncap);
                if (!nb) { c->dead = 1; break; }
                c->in_buf = nb;
                c->in_cap = ncap;
            }
            memcpy(c->in_buf + c->in_len, tmp, (size_t)r);
            c->in_len += (size_t)r;
            any = 1;
        }
        if (!c->dead && process_client_input(srv, i)) any = 1;
        // Flush outgoing bytes
        while (!c->dead && c->out_len > 0) {
            int64_t w = srv->io.send(srv->io.ctx, c->conn, c->out_buf, c->out_len);
            if (w == X11_IO_AGAIN) break;
            if (w <= 0) { c->dead = 1; break; }
            memmove(c->out_buf, c->out_buf + w, c->out_len - (size_t)w);
            c->out_len -= (size_t)w;
            any = 1;
        }
        if (c->dead) { close_client(srv, i); any = 1; }
    }
    int wait_ms = flush_dirty_windows(srv);
    if (moved) *moved = any;
    return wait_ms;
}

void x11_server_callbacks(X11Server *srv, HostDisplayCallbacks *out) {
    memset(out, 0, sizeof(*out));
    out->ctx = srv;
    out->on_pointer_motion = cb_pointer_motion;
    out->on_pointer_button = cb_pointer_button;
    out->on_pointer_axis = cb_pointer_axis;
    out->on_scroll_precise = cb_scroll_precise;
    out->on_key = cb_key;
    out->on_focus = cb_focus;
    out->on_configure = cb_configure;
    out->on_close = cb_close;
    out->on_webview_event = cb_webview_event;
}

// ── Snapshot Serialization / Restoration (display.x11 v1) ────────────────────

static void x11_reset_state(X11Server *srv) {
    for (int i = 0; i < X11_MAX_CLIENTS; ++i) close_client(srv, i);
    for (int i = 0; i < X11_MAX_WINDOWS; ++i) free_window_slot(srv, &srv->windows[i]);
    for (int i = 0; i < X11_MAX_PIXMAPS; ++i) {
        if (srv->pixmaps[i].used && !srv->pixmaps[i].shm_seg) free(srv->pixmaps[i].pixels);
        srv->pixmaps[i] = (X11Pixmap){0};
    }
    for (int i = 0; i < X11_MAX_GCS; ++i) {
        free(srv->gcs[i].clips);
        srv->gcs[i] = (X11GC){0};
    }
    for (int i = 0; i < X11_MAX_PICTS; ++i) {
        free(srv->picts[i].clips);
        srv->picts[i] = (X11Picture){0};
    }
    for (int i = 0; i < X11_MAX_GLYPHSETS; ++i) {
        if (srv->glyphsets[i].used) {
            for (size_t k = 0; k < srv->glyphsets[i].count; ++k) free(srv->glyphsets[i].glyphs[k].pixels);
            free(srv->glyphsets[i].glyphs);
        }
        srv->glyphsets[i] = (X11GlyphSet){0};
    }
    for (int i = 0; i < X11_MAX_SHMS; ++i) {
        if (srv->shms[i].used) {
            if (srv->shms[i].view && srv->io.unmap_fd)
                srv->io.unmap_fd(srv->io.ctx, srv->shms[i].view, srv->shms[i].size);
            if (srv->shms[i].fd >= 0 && srv->io.close) srv->io.close(srv->io.ctx, srv->shms[i].fd);
        }
        srv->shms[i] = (X11ShmSeg){0};
    }
    for (uint32_t i = 1; i < srv->atom_count; ++i) {
        free(srv->atoms[i]);
        srv->atoms[i] = NULL;
    }
    srv->atom_count = 1;
    memset(srv->win_hash, 0, sizeof(srv->win_hash));
    memset(srv->pm_hash, 0, sizeof(srv->pm_hash));
    memset(srv->gc_hash, 0, sizeof(srv->gc_hash));
    memset(srv->pict_hash, 0, sizeof(srv->pict_hash));
    memset(srv->selections, 0, sizeof(srv->selections));
    srv->win_hi = 0;
    srv->focus_win = 0;
    srv->pointer_win = 0;
    srv->grab_win = 0;
    srv->drag_win = 0;
    srv->key_mods = 0;
    srv->webview_client = -1;
    free(srv->wv_global_ua_json);
    srv->wv_global_ua_json = NULL;
    for (int i = 0; i < X11_MAX_WEBVIEWS; ++i) wv_free_slot(&srv->webviews[i]);
}

int x11_server_snapshot_save(const X11Server *srv, SnapshotWriter *out, const X11SnapshotOps *ops) {
    if (!srv || !out || !ops || !ops->save_conn || !ops->save_file) return -1;

    // 1. Header
    snapshot_put_u32(out, (uint32_t)srv->screen_w);
    snapshot_put_u32(out, (uint32_t)srv->screen_h);
    snapshot_put_u32(out, srv->next_z);
    snapshot_put_u32(out, srv->focus_win);
    snapshot_put_u32(out, srv->pointer_win);
    snapshot_put_u16(out, (uint16_t)srv->pointer_x);
    snapshot_put_u16(out, (uint16_t)srv->pointer_y);
    snapshot_put_u16(out, (uint16_t)srv->pointer_root_x);
    snapshot_put_u16(out, (uint16_t)srv->pointer_root_y);
    snapshot_put_u32(out, (uint32_t)(int32_t)srv->webview_client);

    // 2. Selections
    for (size_t i = 0; i < 16; ++i) {
        snapshot_put_u32(out, srv->selections[i].atom);
        snapshot_put_u32(out, srv->selections[i].owner);
        snapshot_put_u32(out, srv->selections[i].time);
    }

    // 3. Atoms
    snapshot_put_u32(out, srv->atom_count);
    for (uint32_t i = 1; i < srv->atom_count; ++i)
        snapshot_put_string(out, srv->atoms[i] ? srv->atoms[i] : "");

    // 4. Clients
    uint32_t nclients = 0;
    for (int i = 0; i < X11_MAX_CLIENTS; ++i)
        if (srv->clients[i].used && !srv->clients[i].dead) ++nclients;
    snapshot_put_u32(out, nclients);
    for (int i = 0; i < X11_MAX_CLIENTS; ++i) {
        const X11Client *c = &srv->clients[i];
        if (!c->used || c->dead) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_u8(out, (uint8_t)c->setup_done);
        snapshot_put_u16(out, c->seq);
        snapshot_put_u32(out, c->id_base);
        snapshot_put_u32(out, c->id_mask);
        int err = ops->save_conn(ops->ctx, c->conn, out);
        if (err) return err;
        snapshot_put_u32(out, (uint32_t)c->in_len);
        if (c->in_len) snapshot_put_bytes(out, c->in_buf, c->in_len);
        snapshot_put_u32(out, (uint32_t)c->out_len);
        if (c->out_len) snapshot_put_bytes(out, c->out_buf, c->out_len);
        snapshot_put_u32(out, (uint32_t)c->in_fd_count);
        for (size_t k = 0; k < c->in_fd_count; ++k) {
            err = ops->save_file(ops->ctx, c->in_fds[k], out);
            if (err) return err;
        }
    }

    // 5. SHM segments
    uint32_t nshms = 0;
    for (int i = 0; i < X11_MAX_SHMS; ++i)
        if (srv->shms[i].used) ++nshms;
    snapshot_put_u32(out, nshms);
    for (int i = 0; i < X11_MAX_SHMS; ++i) {
        const X11ShmSeg *s = &srv->shms[i];
        if (!s->used) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_u32(out, s->id);
        snapshot_put_u32(out, (uint32_t)(int32_t)s->client_idx);
        snapshot_put_u64(out, (uint64_t)s->size);
        int err = ops->save_file(ops->ctx, s->fd, out);
        if (err) return err;
    }

    // 6. Windows
    uint32_t nwins = 0;
    for (int i = 0; i < X11_MAX_WINDOWS; ++i)
        if (srv->windows[i].used) ++nwins;
    snapshot_put_u32(out, nwins);
    for (int i = 0; i < X11_MAX_WINDOWS; ++i) {
        const X11Window *w = &srv->windows[i];
        if (!w->used) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_u32(out, w->id);
        snapshot_put_u32(out, w->parent_id);
        snapshot_put_u32(out, (uint32_t)(int32_t)w->client_idx);
        snapshot_put_u16(out, (uint16_t)w->x);
        snapshot_put_u16(out, (uint16_t)w->y);
        snapshot_put_u16(out, w->w);
        snapshot_put_u16(out, w->h);
        snapshot_put_u8(out, w->depth);
        snapshot_put_u16(out, w->cls);
        snapshot_put_u32(out, w->visual);
        snapshot_put_u32(out, w->event_mask);
        snapshot_put_u32(out, w->bg_pixel);
        snapshot_put_u8(out, (uint8_t)w->override_redirect);
        snapshot_put_u8(out, (uint8_t)w->mapped);
        snapshot_put_u32(out, w->z_order);
        snapshot_put_u16(out, (uint16_t)w->first_child);
        snapshot_put_u16(out, (uint16_t)w->next_sibling);
        snapshot_put_u32(out, w->gpu_res);
        snapshot_put_u32(out, (uint32_t)w->prop_count);
        for (size_t k = 0; k < w->prop_count; ++k) {
            snapshot_put_u32(out, w->props[k].atom);
            snapshot_put_u32(out, w->props[k].type);
            snapshot_put_u8(out, w->props[k].format);
            snapshot_put_u32(out, (uint32_t)w->props[k].len);
            if (w->props[k].len) snapshot_put_bytes(out, w->props[k].data, w->props[k].len);
        }
        int has_px = w->pixels && w->pixels_w > 0 && w->pixels_h > 0;
        snapshot_put_u32(out, has_px ? (uint32_t)w->pixels_w : 0);
        snapshot_put_u32(out, has_px ? (uint32_t)w->pixels_h : 0);
        if (has_px) snapshot_put_bytes(out, w->pixels, (size_t)w->pixels_w * (size_t)w->pixels_h * 4u);
    }

    // 7. Pixmaps
    uint32_t npms = 0;
    for (int i = 0; i < X11_MAX_PIXMAPS; ++i)
        if (srv->pixmaps[i].used) ++npms;
    snapshot_put_u32(out, npms);
    for (int i = 0; i < X11_MAX_PIXMAPS; ++i) {
        const X11Pixmap *p = &srv->pixmaps[i];
        if (!p->used) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_u32(out, p->id);
        snapshot_put_u32(out, (uint32_t)(int32_t)p->client_idx);
        snapshot_put_u16(out, p->w);
        snapshot_put_u16(out, p->h);
        snapshot_put_u8(out, p->depth);
        snapshot_put_u32(out, p->shm_seg);
        snapshot_put_u32(out, p->shm_off);
        uint8_t has_px = (p->pixels && !p->shm_seg && p->w && p->h) ? 1 : 0;
        snapshot_put_u8(out, has_px);
        if (has_px) snapshot_put_bytes(out, p->pixels, (size_t)p->w * (size_t)p->h * 4u);
    }

    // 8. GCs
    uint32_t ngcs = 0;
    for (int i = 0; i < X11_MAX_GCS; ++i)
        if (srv->gcs[i].used) ++ngcs;
    snapshot_put_u32(out, ngcs);
    for (int i = 0; i < X11_MAX_GCS; ++i) {
        const X11GC *g = &srv->gcs[i];
        if (!g->used) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_u32(out, g->id);
        snapshot_put_u32(out, (uint32_t)(int32_t)g->client_idx);
        snapshot_put_u32(out, g->fg);
        snapshot_put_u32(out, g->bg);
        snapshot_put_u16(out, (uint16_t)g->clip_ox);
        snapshot_put_u16(out, (uint16_t)g->clip_oy);
        snapshot_put_u8(out, g->has_clip);
        snapshot_put_u32(out, (uint32_t)g->clip_count);
        for (size_t k = 0; k < g->clip_count; ++k) {
            snapshot_put_u16(out, (uint16_t)g->clips[k].x);
            snapshot_put_u16(out, (uint16_t)g->clips[k].y);
            snapshot_put_u16(out, g->clips[k].w);
            snapshot_put_u16(out, g->clips[k].h);
        }
    }

    // 9. Pictures
    uint32_t npicts = 0;
    for (int i = 0; i < X11_MAX_PICTS; ++i)
        if (srv->picts[i].used) ++npicts;
    snapshot_put_u32(out, npicts);
    for (int i = 0; i < X11_MAX_PICTS; ++i) {
        const X11Picture *p = &srv->picts[i];
        if (!p->used) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_u32(out, p->id);
        snapshot_put_u32(out, (uint32_t)(int32_t)p->client_idx);
        snapshot_put_u32(out, p->drawable);
        snapshot_put_u32(out, p->format);
        snapshot_put_u32(out, p->fill_argb);
        snapshot_put_u8(out, (uint8_t)p->is_solid);
        snapshot_put_u8(out, (uint8_t)p->is_grad);
        snapshot_put_u32(out, (uint32_t)p->g_x1);
        snapshot_put_u32(out, (uint32_t)p->g_y1);
        snapshot_put_u32(out, (uint32_t)p->g_x2);
        snapshot_put_u32(out, (uint32_t)p->g_y2);
        snapshot_put_u32(out, p->g_c0);
        snapshot_put_u32(out, p->g_c1);
        snapshot_put_u8(out, (uint8_t)p->repeat);
        snapshot_put_u16(out, (uint16_t)p->clip_ox);
        snapshot_put_u16(out, (uint16_t)p->clip_oy);
        snapshot_put_u8(out, p->has_clip);
        snapshot_put_u32(out, (uint32_t)p->clip_count);
        for (size_t k = 0; k < p->clip_count; ++k) {
            snapshot_put_u16(out, (uint16_t)p->clips[k].x);
            snapshot_put_u16(out, (uint16_t)p->clips[k].y);
            snapshot_put_u16(out, p->clips[k].w);
            snapshot_put_u16(out, p->clips[k].h);
        }
    }

    // 10. GlyphSets
    uint32_t ngs = 0;
    for (int i = 0; i < X11_MAX_GLYPHSETS; ++i)
        if (srv->glyphsets[i].used) ++ngs;
    snapshot_put_u32(out, ngs);
    for (int i = 0; i < X11_MAX_GLYPHSETS; ++i) {
        const X11GlyphSet *gs = &srv->glyphsets[i];
        if (!gs->used) continue;
        snapshot_put_u32(out, (uint32_t)i);
        snapshot_put_u32(out, gs->id);
        snapshot_put_u32(out, (uint32_t)(int32_t)gs->client_idx);
        snapshot_put_u32(out, gs->format);
        snapshot_put_u32(out, (uint32_t)gs->count);
        for (size_t k = 0; k < gs->count; ++k) {
            const X11Glyph *g = &gs->glyphs[k];
            snapshot_put_u32(out, g->id);
            snapshot_put_u16(out, g->w);
            snapshot_put_u16(out, g->h);
            snapshot_put_u16(out, (uint16_t)g->x);
            snapshot_put_u16(out, (uint16_t)g->y);
            snapshot_put_u16(out, (uint16_t)g->x_off);
            snapshot_put_u16(out, (uint16_t)g->y_off);
            uint8_t has_px = (g->pixels && g->w && g->h) ? 1 : 0;
            snapshot_put_u8(out, has_px);
            if (has_px) snapshot_put_bytes(out, g->pixels, (size_t)g->w * (size_t)g->h * 4u);
        }
    }

    // 11. Declarative WebView states (reloaded on restore)
    uint32_t nwvs = 0;
    for (int i = 0; i < X11_MAX_WEBVIEWS; ++i)
        if (srv->webviews[i].used) ++nwvs;
    snapshot_put_u32(out, nwvs);
    for (int i = 0; i < X11_MAX_WEBVIEWS; ++i) {
        const X11WebViewState *wv = &srv->webviews[i];
        if (!wv->used) continue;
        snapshot_put_u32(out, (uint32_t)wv->id);
        const char *fields[4] = {wv->create_json, wv->ua_json, wv->load_json, wv->geom_json};
        for (int f = 0; f < 4; ++f) {
            uint32_t flen = fields[f] ? (uint32_t)strlen(fields[f]) : 0;
            snapshot_put_u32(out, flen);
            if (flen) snapshot_put_bytes(out, fields[f], flen);
        }
        snapshot_put_u8(out, wv->reg_count);
        for (uint8_t r = 0; r < wv->reg_count; ++r) {
            uint32_t rlen = wv->reg_jsons[r] ? (uint32_t)strlen(wv->reg_jsons[r]) : 0;
            snapshot_put_u32(out, rlen);
            if (rlen) snapshot_put_bytes(out, wv->reg_jsons[r], rlen);
        }
        snapshot_put_u8(out, wv->script_count);
        for (uint8_t s = 0; s < wv->script_count; ++s) {
            uint32_t slen = wv->script_jsons[s] ? (uint32_t)strlen(wv->script_jsons[s]) : 0;
            snapshot_put_u32(out, slen);
            if (slen) snapshot_put_bytes(out, wv->script_jsons[s], slen);
        }
    }
    uint32_t gua_len = srv->wv_global_ua_json ? (uint32_t)strlen(srv->wv_global_ua_json) : 0;
    snapshot_put_u32(out, gua_len);
    if (gua_len) snapshot_put_bytes(out, srv->wv_global_ua_json, gua_len);
    return out->error;
}

int x11_server_snapshot_restore(X11Server *srv, SnapshotReader *in, const X11SnapshotOps *ops) {
    if (!srv || !in || !ops || !ops->restore_conn || !ops->restore_file) return -1;
    x11_reset_state(srv);

    // 1. Header
    srv->screen_w = (int32_t)snapshot_get_u32(in);
    srv->screen_h = (int32_t)snapshot_get_u32(in);
    srv->next_z = snapshot_get_u32(in);
    srv->focus_win = snapshot_get_u32(in);
    srv->pointer_win = snapshot_get_u32(in);
    srv->pointer_x = (int16_t)snapshot_get_u16(in);
    srv->pointer_y = (int16_t)snapshot_get_u16(in);
    srv->pointer_root_x = (int16_t)snapshot_get_u16(in);
    srv->pointer_root_y = (int16_t)snapshot_get_u16(in);
    srv->webview_client = (int)(int32_t)snapshot_get_u32(in);
    if (in->error) return in->error;

    // 2. Selections
    for (size_t i = 0; i < 16; ++i) {
        srv->selections[i].atom = snapshot_get_u32(in);
        srv->selections[i].owner = snapshot_get_u32(in);
        srv->selections[i].time = snapshot_get_u32(in);
    }

    // 3. Atoms
    uint32_t ac = snapshot_get_u32(in);
    if (in->error || ac < 1 || ac > X11_MAX_ATOMS) return -1;
    srv->atom_count = ac;
    for (uint32_t i = 1; i < ac; ++i) {
        char name[256];
        snapshot_get_string(in, name, sizeof(name));
        if (in->error) return in->error;
        srv->atoms[i] = strdup(name);
        if (!srv->atoms[i]) return -1;
    }
    srv->a_wm_name = intern_cstr(srv, "WM_NAME");
    srv->a_net_wm_name = intern_cstr(srv, "_NET_WM_NAME");
    srv->a_utf8_string = intern_cstr(srv, "UTF8_STRING");
    srv->a_string = intern_cstr(srv, "STRING");
    srv->a_wm_protocols = intern_cstr(srv, "WM_PROTOCOLS");
    srv->a_wm_delete_window = intern_cstr(srv, "WM_DELETE_WINDOW");
    srv->a_net_supported = intern_cstr(srv, "_NET_SUPPORTED");
    srv->a_net_active_window = intern_cstr(srv, "_NET_ACTIVE_WINDOW");
    srv->a_clipboard = intern_cstr(srv, "CLIPBOARD");
    srv->a_targets = intern_cstr(srv, "TARGETS");

    // 4. Clients
    uint32_t nclients = snapshot_get_u32(in);
    if (in->error || nclients > X11_MAX_CLIENTS) return -1;
    for (uint32_t k = 0; k < nclients; ++k) {
        uint32_t slot = snapshot_get_u32(in);
        if (in->error || slot >= X11_MAX_CLIENTS) return -1;
        X11Client *c = &srv->clients[slot];
        *c = (X11Client){.used = 1, .conn = -1};
        c->setup_done = snapshot_get_u8(in);
        c->seq = snapshot_get_u16(in);
        c->id_base = snapshot_get_u32(in);
        c->id_mask = snapshot_get_u32(in);
        int err = ops->restore_conn(ops->ctx, in, &c->conn);
        if (err) return err;
        uint32_t ilen = snapshot_get_u32(in);
        if (in->error || ilen > (16u << 20)) return -1;
        if (ilen) {
            c->in_buf = malloc(ilen);
            if (!c->in_buf) return -1;
            snapshot_get_bytes(in, c->in_buf, ilen);
            c->in_len = c->in_cap = ilen;
        }
        uint32_t olen = snapshot_get_u32(in);
        if (in->error || olen > (16u << 20)) return -1;
        if (olen) {
            c->out_buf = malloc(olen);
            if (!c->out_buf) return -1;
            snapshot_get_bytes(in, c->out_buf, olen);
            c->out_len = c->out_cap = olen;
        }
        uint32_t nfds = snapshot_get_u32(in);
        if (in->error || nfds > X11_MAX_FDS) return -1;
        for (uint32_t f = 0; f < nfds; ++f) {
            int64_t fd = -1;
            err = ops->restore_file(ops->ctx, in, &fd);
            if (err) return err;
            if (fd >= 0) c->in_fds[c->in_fd_count++] = fd;
        }
    }

    // 5. SHM segments
    uint32_t nshms = snapshot_get_u32(in);
    if (in->error || nshms > X11_MAX_SHMS) return -1;
    for (uint32_t k = 0; k < nshms; ++k) {
        uint32_t slot = snapshot_get_u32(in);
        if (in->error || slot >= X11_MAX_SHMS) return -1;
        X11ShmSeg *s = &srv->shms[slot];
        *s = (X11ShmSeg){.used = 1, .fd = -1};
        s->id = snapshot_get_u32(in);
        s->client_idx = (int)(int32_t)snapshot_get_u32(in);
        s->size = (size_t)snapshot_get_u64(in);
        int err = ops->restore_file(ops->ctx, in, &s->fd);
        if (err) return err;
        if (s->fd >= 0 && s->size > 0 && srv->io.map_fd)
            s->view = (const uint8_t *)srv->io.map_fd(srv->io.ctx, s->fd, s->size);
    }

    // 6. Windows
    uint32_t nwins = snapshot_get_u32(in);
    if (in->error || nwins > X11_MAX_WINDOWS) return -1;
    for (uint32_t k = 0; k < nwins; ++k) {
        uint32_t slot = snapshot_get_u32(in);
        if (in->error || slot >= X11_MAX_WINDOWS) return -1;
        X11Window *w = &srv->windows[slot];
        *w = (X11Window){.used = 1, .first_child = -1, .next_sibling = -1};
        w->id = snapshot_get_u32(in);
        w->parent_id = snapshot_get_u32(in);
        w->client_idx = (int)(int32_t)snapshot_get_u32(in);
        w->x = (int16_t)snapshot_get_u16(in);
        w->y = (int16_t)snapshot_get_u16(in);
        w->w = snapshot_get_u16(in);
        w->h = snapshot_get_u16(in);
        w->depth = snapshot_get_u8(in);
        w->cls = snapshot_get_u16(in);
        w->visual = snapshot_get_u32(in);
        w->event_mask = snapshot_get_u32(in);
        w->bg_pixel = snapshot_get_u32(in);
        w->override_redirect = snapshot_get_u8(in);
        w->mapped = snapshot_get_u8(in);
        w->z_order = snapshot_get_u32(in);
        w->first_child = (int16_t)snapshot_get_u16(in);
        w->next_sibling = (int16_t)snapshot_get_u16(in);
        w->gpu_res = snapshot_get_u32(in);
        uint32_t nprops = snapshot_get_u32(in);
        if (in->error || nprops > X11_MAX_PROPS) return -1;
        w->prop_count = nprops;
        for (uint32_t p = 0; p < nprops; ++p) {
            w->props[p].atom = snapshot_get_u32(in);
            w->props[p].type = snapshot_get_u32(in);
            w->props[p].format = snapshot_get_u8(in);
            uint32_t plen = snapshot_get_u32(in);
            if (in->error || plen > (4u << 20)) return -1;
            w->props[p].len = plen;
            if (plen) {
                w->props[p].data = malloc(plen);
                if (!w->props[p].data) return -1;
                snapshot_get_bytes(in, w->props[p].data, plen);
            }
        }
        uint32_t pw = snapshot_get_u32(in), ph = snapshot_get_u32(in);
        if (in->error || pw > 16384 || ph > 16384) return -1;
        if (pw > 0 && ph > 0) {
            size_t nbytes = (size_t)pw * (size_t)ph * 4u;
            w->pixels = malloc(nbytes);
            if (!w->pixels) return -1;
            snapshot_get_bytes(in, w->pixels, nbytes);
            w->pixels_w = (int)pw;
            w->pixels_h = (int)ph;
        }
        if ((int)slot >= srv->win_hi) srv->win_hi = (int)slot + 1;
    }

    // 7. Pixmaps
    uint32_t npms = snapshot_get_u32(in);
    if (in->error || npms > X11_MAX_PIXMAPS) return -1;
    for (uint32_t k = 0; k < npms; ++k) {
        uint32_t slot = snapshot_get_u32(in);
        if (in->error || slot >= X11_MAX_PIXMAPS) return -1;
        X11Pixmap *p = &srv->pixmaps[slot];
        *p = (X11Pixmap){.used = 1};
        p->id = snapshot_get_u32(in);
        p->client_idx = (int)(int32_t)snapshot_get_u32(in);
        p->w = snapshot_get_u16(in);
        p->h = snapshot_get_u16(in);
        p->depth = snapshot_get_u8(in);
        p->shm_seg = snapshot_get_u32(in);
        p->shm_off = snapshot_get_u32(in);
        uint8_t has_px = snapshot_get_u8(in);
        if (in->error) return in->error;
        if (has_px && p->w && p->h) {
            size_t nbytes = (size_t)p->w * (size_t)p->h * 4u;
            p->pixels = malloc(nbytes);
            if (!p->pixels) return -1;
            snapshot_get_bytes(in, p->pixels, nbytes);
        }
    }

    // 8. GCs
    uint32_t ngcs = snapshot_get_u32(in);
    if (in->error || ngcs > X11_MAX_GCS) return -1;
    for (uint32_t k = 0; k < ngcs; ++k) {
        uint32_t slot = snapshot_get_u32(in);
        if (in->error || slot >= X11_MAX_GCS) return -1;
        X11GC *g = &srv->gcs[slot];
        *g = (X11GC){.used = 1};
        g->id = snapshot_get_u32(in);
        g->client_idx = (int)(int32_t)snapshot_get_u32(in);
        g->fg = snapshot_get_u32(in);
        g->bg = snapshot_get_u32(in);
        g->clip_ox = (int16_t)snapshot_get_u16(in);
        g->clip_oy = (int16_t)snapshot_get_u16(in);
        g->has_clip = snapshot_get_u8(in);
        uint32_t nclips = snapshot_get_u32(in);
        if (in->error || nclips > 65536) return -1;
        if (nclips) {
            g->clips = malloc(nclips * sizeof(X11Rect));
            if (!g->clips) return -1;
            g->clip_count = nclips;
            for (uint32_t c = 0; c < nclips; ++c) {
                g->clips[c].x = (int16_t)snapshot_get_u16(in);
                g->clips[c].y = (int16_t)snapshot_get_u16(in);
                g->clips[c].w = snapshot_get_u16(in);
                g->clips[c].h = snapshot_get_u16(in);
            }
        }
    }

    // 9. Pictures
    uint32_t npicts = snapshot_get_u32(in);
    if (in->error || npicts > X11_MAX_PICTS) return -1;
    for (uint32_t k = 0; k < npicts; ++k) {
        uint32_t slot = snapshot_get_u32(in);
        if (in->error || slot >= X11_MAX_PICTS) return -1;
        X11Picture *p = &srv->picts[slot];
        *p = (X11Picture){.used = 1};
        p->id = snapshot_get_u32(in);
        p->client_idx = (int)(int32_t)snapshot_get_u32(in);
        p->drawable = snapshot_get_u32(in);
        p->format = snapshot_get_u32(in);
        p->fill_argb = snapshot_get_u32(in);
        p->is_solid = snapshot_get_u8(in);
        p->is_grad = snapshot_get_u8(in);
        p->g_x1 = (int32_t)snapshot_get_u32(in);
        p->g_y1 = (int32_t)snapshot_get_u32(in);
        p->g_x2 = (int32_t)snapshot_get_u32(in);
        p->g_y2 = (int32_t)snapshot_get_u32(in);
        p->g_c0 = snapshot_get_u32(in);
        p->g_c1 = snapshot_get_u32(in);
        p->repeat = snapshot_get_u8(in);
        p->clip_ox = (int16_t)snapshot_get_u16(in);
        p->clip_oy = (int16_t)snapshot_get_u16(in);
        p->has_clip = snapshot_get_u8(in);
        uint32_t nclips = snapshot_get_u32(in);
        if (in->error || nclips > 65536) return -1;
        if (nclips) {
            p->clips = malloc(nclips * sizeof(X11Rect));
            if (!p->clips) return -1;
            p->clip_count = nclips;
            for (uint32_t c = 0; c < nclips; ++c) {
                p->clips[c].x = (int16_t)snapshot_get_u16(in);
                p->clips[c].y = (int16_t)snapshot_get_u16(in);
                p->clips[c].w = snapshot_get_u16(in);
                p->clips[c].h = snapshot_get_u16(in);
            }
        }
    }

    // 10. GlyphSets
    uint32_t ngs = snapshot_get_u32(in);
    if (in->error || ngs > X11_MAX_GLYPHSETS) return -1;
    for (uint32_t k = 0; k < ngs; ++k) {
        uint32_t slot = snapshot_get_u32(in);
        if (in->error || slot >= X11_MAX_GLYPHSETS) return -1;
        X11GlyphSet *gs = &srv->glyphsets[slot];
        *gs = (X11GlyphSet){.used = 1};
        gs->id = snapshot_get_u32(in);
        gs->client_idx = (int)(int32_t)snapshot_get_u32(in);
        gs->format = snapshot_get_u32(in);
        uint32_t cnt = snapshot_get_u32(in);
        if (in->error || cnt > 65536) return -1;
        if (cnt) {
            gs->glyphs = calloc(cnt, sizeof(X11Glyph));
            if (!gs->glyphs) return -1;
            gs->count = gs->cap = cnt;
            for (uint32_t g = 0; g < cnt; ++g) {
                X11Glyph *gl = &gs->glyphs[g];
                gl->id = snapshot_get_u32(in);
                gl->w = snapshot_get_u16(in);
                gl->h = snapshot_get_u16(in);
                gl->x = (int16_t)snapshot_get_u16(in);
                gl->y = (int16_t)snapshot_get_u16(in);
                gl->x_off = (int16_t)snapshot_get_u16(in);
                gl->y_off = (int16_t)snapshot_get_u16(in);
                uint8_t has_px = snapshot_get_u8(in);
                if (in->error) return in->error;
                if (has_px && gl->w && gl->h) {
                    size_t nbytes = (size_t)gl->w * (size_t)gl->h * 4u;
                    gl->pixels = malloc(nbytes);
                    if (!gl->pixels) return -1;
                    snapshot_get_bytes(in, gl->pixels, nbytes);
                }
            }
        }
    }
    if (in->error) return in->error;

    // 11. Optional declarative WebView states (reloadable host iframes)
    if (in->position < in->size) {
        uint32_t nwvs = snapshot_get_u32(in);
        if (in->error || nwvs > X11_MAX_WEBVIEWS) return -1;
        for (uint32_t k = 0; k < nwvs; ++k) {
            X11WebViewState *wv = &srv->webviews[k];
            *wv = (X11WebViewState){.used = 1, .id = (int32_t)snapshot_get_u32(in)};
            char **fields[4] = {&wv->create_json, &wv->ua_json, &wv->load_json, &wv->geom_json};
            for (int f = 0; f < 4; ++f) {
                uint32_t flen = snapshot_get_u32(in);
                if (in->error || flen > (1u << 20)) return -1;
                if (flen) {
                    char *buf = malloc(flen + 1);
                    if (!buf) return -1;
                    snapshot_get_bytes(in, buf, flen);
                    buf[flen] = '\0';
                    *fields[f] = buf;
                }
            }
            uint8_t rc = snapshot_get_u8(in);
            if (in->error || rc > X11_MAX_WV_REGS) return -1;
            for (uint8_t r = 0; r < rc; ++r) {
                uint32_t rlen = snapshot_get_u32(in);
                if (in->error || rlen > (1u << 20)) return -1;
                if (rlen) {
                    char *buf = malloc(rlen + 1);
                    if (!buf) return -1;
                    snapshot_get_bytes(in, buf, rlen);
                    buf[rlen] = '\0';
                    wv->reg_jsons[wv->reg_count++] = buf;
                }
            }
            uint8_t sc = snapshot_get_u8(in);
            if (in->error || sc > X11_MAX_WV_SCRIPTS) return -1;
            for (uint8_t s = 0; s < sc; ++s) {
                uint32_t slen = snapshot_get_u32(in);
                if (in->error || slen > (1u << 20)) return -1;
                if (slen) {
                    char *buf = malloc(slen + 1);
                    if (!buf) return -1;
                    snapshot_get_bytes(in, buf, slen);
                    buf[slen] = '\0';
                    wv->script_jsons[wv->script_count++] = buf;
                }
            }
        }
        if (in->error) return in->error;
        if (in->position < in->size) {
            uint32_t gua_len = snapshot_get_u32(in);
            if (in->error || gua_len > (1u << 20)) return -1;
            if (gua_len) {
                char *buf = malloc(gua_len + 1);
                if (!buf) return -1;
                snapshot_get_bytes(in, buf, gua_len);
                buf[gua_len] = '\0';
                srv->wv_global_ua_json = buf;
            }
        }
        if (in->error) return in->error;
    }

    // Recreate host windows for all mapped toplevel windows and present their restored pixels!
    if (srv->hal.win_create) {
        for (int pass = 0; pass < 2; ++pass) {
            for (int i = 1; i < srv->win_hi; ++i) {
                X11Window *w = &srv->windows[i];
                if (!w->used || !w->mapped || w->parent_id != X11_ROOT_WIN || w->cls == 2) continue;
                if ((pass == 0 && w->override_redirect) || (pass == 1 && !w->override_redirect)) continue;
                uint32_t hwid = X11_WIN_ID_FLAG | (uint32_t)(i + 1);
                HostPopupPlacement popup = {0, w->x, w->y};
                HostWindowPolicy policy = {.native_resize = 1};
                if (srv->hal.win_create(srv->hal.ctx, hwid, w->w, w->h, "X11", w->override_redirect, popup, policy) == 0) {
                    w->host_win_id = hwid;
                    for (size_t p = 0; p < w->prop_count; ++p)
                        update_window_title_from_prop(srv, w, w->props[p].atom, w->props[p].data, w->props[p].len);
                    w->dirty = 1;
                    w->dirty_x0 = 0;
                    w->dirty_y0 = 0;
                    w->dirty_x1 = w->w;
                    w->dirty_y1 = w->h;
                    srv->any_dirty = 1;
                    present_window(srv, w);
                }
            }
        }
    }
    // Replay declarative WebView specs so host iframes reload cleanly after restore.
    if (srv->hal.webview_cmd) {
        if (srv->wv_global_ua_json)
            srv->hal.webview_cmd(srv->hal.ctx, srv->wv_global_ua_json, strlen(srv->wv_global_ua_json));
        for (int i = 0; i < X11_MAX_WEBVIEWS; ++i) {
            const X11WebViewState *wv = &srv->webviews[i];
            if (!wv->used) continue;
            if (wv->create_json) srv->hal.webview_cmd(srv->hal.ctx, wv->create_json, strlen(wv->create_json));
            if (wv->ua_json) srv->hal.webview_cmd(srv->hal.ctx, wv->ua_json, strlen(wv->ua_json));
            for (uint8_t r = 0; r < wv->reg_count; ++r)
                if (wv->reg_jsons[r]) srv->hal.webview_cmd(srv->hal.ctx, wv->reg_jsons[r], strlen(wv->reg_jsons[r]));
            for (uint8_t s = 0; s < wv->script_count; ++s)
                if (wv->script_jsons[s])
                    srv->hal.webview_cmd(srv->hal.ctx, wv->script_jsons[s], strlen(wv->script_jsons[s]));
            if (wv->load_json) srv->hal.webview_cmd(srv->hal.ctx, wv->load_json, strlen(wv->load_json));
            if (wv->geom_json) srv->hal.webview_cmd(srv->hal.ctx, wv->geom_json, strlen(wv->geom_json));
        }
    }
    return 0;
}

void x11_present_gpu_windows(X11Server *srv) {
    if (!srv || !srv->hal.win_create || !srv->hal.win_present_gpu) return;
    for (int i = 1; i < srv->win_hi; ++i) {
        X11Window *w = &srv->windows[i];
        if (!w->used || !w->mapped || !w->gpu_res || w->cls == 2) continue;
        if (w->w <= 0 || w->h <= 0) continue;
        if (!w->host_win_id && w->parent_id != X11_ROOT_WIN) {
            int ox = 0, oy = 0;
            X11Window *host = find_parent_host(srv, w, &ox, &oy);
            if (host && host->host_win_id) {
                uint32_t hwid = X11_WIN_ID_FLAG | (uint32_t)(i + 1);
                HostPopupPlacement popup = {host->host_win_id, ox, oy};
                HostWindowPolicy policy = {0};
                if (srv->hal.win_create(srv->hal.ctx, hwid, w->w, w->h, "", 1, popup, policy) == 0) {
                    w->host_win_id = hwid;
                    w->gpu_pos_set = 0;
                }
            }
        }
        if (w->host_win_id) {
            sync_gpu_window_pos(srv, w);
            srv->hal.win_present_gpu(srv->hal.ctx, w->host_win_id, w->gpu_res, w->w, w->h, 1, 0);
        }
    }
}
