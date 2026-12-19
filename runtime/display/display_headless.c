#include "display_headless.h"

#include "png.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct HeadlessDisplay {
    HostDisplayCallbacks cb;
    int auto_close;
    int closed_sent;
    uint32_t frames;
    char *clipboard;
    size_t clipboard_len;
    const char *dump_png; // --debug gui-dump-png: each frame presented, as PNG
    int tap_pending;      // --debug gui-tap: a click still to make, at (tap_x, tap_y)
    double tap_x, tap_y;
};

static int hl_win_create(void *ctx, uint32_t win_id, int32_t width, int32_t height,
                         const char *title, int borderless, HostPopupPlacement popup,
                         HostWindowPolicy policy) {
    (void)ctx;
    (void)win_id;
    (void)width;
    (void)height;
    (void)title;
    (void)borderless;
    (void)popup;
    (void)policy;
    return 0;
}

static void hl_win_destroy(void *ctx, uint32_t win_id) { (void)ctx; (void)win_id; }
static void hl_win_set_title(void *ctx, uint32_t win_id, const char *title) { (void)ctx; (void)win_id; (void)title; }
static void hl_win_set_policy(void *ctx, uint32_t win_id, HostWindowPolicy policy) { (void)ctx; (void)win_id; (void)policy; }
static void hl_win_set_content_size(void *ctx, uint32_t win_id, int32_t w, int32_t h) { (void)ctx; (void)win_id; (void)w; (void)h; }
static void hl_win_set_position(void *ctx, uint32_t win_id, int32_t x, int32_t y) { (void)ctx; (void)win_id; (void)x; (void)y; }
static void hl_win_begin_move(void *ctx, uint32_t win_id) { (void)ctx; (void)win_id; }
static void hl_win_begin_resize(void *ctx, uint32_t win_id, uint32_t edges) { (void)ctx; (void)win_id; (void)edges; }
static void hl_win_minimize(void *ctx, uint32_t win_id) { (void)ctx; (void)win_id; }
static void hl_win_set_maximized(void *ctx, uint32_t win_id, int maximized) { (void)ctx; (void)win_id; (void)maximized; }
static void hl_win_set_fullscreen(void *ctx, uint32_t win_id, int fullscreen) { (void)ctx; (void)win_id; (void)fullscreen; }
static void hl_win_set_ime_cursor_rect(void *ctx, uint32_t win_id, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)ctx; (void)win_id; (void)x; (void)y; (void)w; (void)h;
}

static void hl_win_present_argb(void *ctx, uint32_t win_id, const void *pixels,
                                int32_t width, int32_t height, int32_t stride,
                                int32_t scale, int has_alpha) {
    HeadlessDisplay *d = ctx;
    (void)scale;
    (void)has_alpha;
    d->frames++;
    uint32_t center = 0;
    if (pixels && width > 0 && height > 0 && stride >= width * 4) {
        const unsigned char *row = (const unsigned char *)pixels + (size_t)(height / 2) * (size_t)stride;
        memcpy(&center, row + (size_t)(width / 2) * 4u, sizeof(center));
    }
    if (d->frames == 1) {
        fprintf(stderr, "vmia gui headless: win=%u %dx%d pixel=0x%08x frames=%u\n",
                win_id, width, height, center, d->frames);
        fflush(stderr);
    }
    if (d->dump_png && pixels) (void)display_png_write(d->dump_png, pixels, width, height, stride);
    if (d->tap_pending && pixels && width > 0 && height > 0 && stride >= width * 4) {
        // The first frame that shows something (a pixel not black) is what a user would click on.
        int shown = 0;
        for (int32_t y = 0; y < height && !shown; ++y) {
            const unsigned char *row = (const unsigned char *)pixels + (size_t)y * (size_t)stride;
            for (int32_t x = 0; x < width && !shown; ++x) shown = row[x * 4] | row[x * 4 + 1] | row[x * 4 + 2];
        }
        if (shown) {
            d->tap_pending = 0;
            fprintf(stderr, "vmia gui headless: tap win=%u at %.0f,%.0f\n", win_id, d->tap_x, d->tap_y);
            if (d->cb.on_pointer_motion) d->cb.on_pointer_motion(d->cb.ctx, win_id, d->tap_x, d->tap_y, 1);
            if (d->cb.on_pointer_button) {
                d->cb.on_pointer_button(d->cb.ctx, win_id, DISPLAY_BTN_LEFT, 1, 2);
                d->cb.on_pointer_button(d->cb.ctx, win_id, DISPLAY_BTN_LEFT, 0, 3);
            }
        }
    }
    if (d->auto_close && !d->closed_sent) {
        d->closed_sent = 1;
        if (d->cb.on_focus) d->cb.on_focus(d->cb.ctx, win_id, 1);
        if (d->cb.on_key) {
            d->cb.on_key(d->cb.ctx, win_id, 1 /* KEY_ESC */, 1, 0, 0, 0, 1);
            d->cb.on_key(d->cb.ctx, win_id, 1 /* KEY_ESC */, 0, 0, 0, 0, 2);
        }
        if (d->cb.on_close) d->cb.on_close(d->cb.ctx, win_id);
    }
}

static int32_t hl_get_scale(void *ctx) { (void)ctx; return 1; }
static void hl_get_screen_size(void *ctx, int32_t *w, int32_t *h) { (void)ctx; *w = 1280; *h = 800; }

static void hl_clipboard_set_text(void *ctx, const char *utf8, size_t len) {
    HeadlessDisplay *d = ctx;
    char *copy = len ? malloc(len) : NULL;
    if (len && !copy) return;
    if (len) memcpy(copy, utf8, len);
    free(d->clipboard);
    d->clipboard = copy;
    d->clipboard_len = len;
}

static char *hl_clipboard_get_text(void *ctx, size_t *out_len) {
    HeadlessDisplay *d = ctx;
    if (!d->clipboard || !d->clipboard_len) {
        *out_len = 0;
        return NULL;
    }
    char *copy = malloc(d->clipboard_len);
    if (!copy) {
        *out_len = 0;
        return NULL;
    }
    memcpy(copy, d->clipboard, d->clipboard_len);
    *out_len = d->clipboard_len;
    return copy;
}

HeadlessDisplay *headless_display_create(int auto_close_after_frame) {
    HeadlessDisplay *d = calloc(1, sizeof(*d));
    if (d) d->auto_close = auto_close_after_frame;
    return d;
}

void headless_display_set_dump(HeadlessDisplay *d, const char *png) {
    if (d) d->dump_png = png;
}

int headless_display_set_tap(HeadlessDisplay *d, const char *at) {
    double x, y;
    char end;
    if (!d || !at || sscanf(at, "%lf,%lf%c", &x, &y, &end) != 2 || x < 0 || y < 0) return -1;
    d->tap_x = x;
    d->tap_y = y;
    d->tap_pending = 1;
    return 0;
}

void headless_display_set_callbacks(HeadlessDisplay *d, const HostDisplayCallbacks *cb) {
    if (d && cb) d->cb = *cb;
}

HostDisplayHal headless_display_hal(HeadlessDisplay *d) {
    return (HostDisplayHal){
        .ctx = d,
        .win_create = hl_win_create,
        .win_destroy = hl_win_destroy,
        .win_set_title = hl_win_set_title,
        .win_set_policy = hl_win_set_policy,
        .win_set_content_size = hl_win_set_content_size,
        .win_set_position = hl_win_set_position,
        .win_begin_move = hl_win_begin_move,
        .win_begin_resize = hl_win_begin_resize,
        .win_minimize = hl_win_minimize,
        .win_set_maximized = hl_win_set_maximized,
        .win_set_fullscreen = hl_win_set_fullscreen,
        .win_set_ime_cursor_rect = hl_win_set_ime_cursor_rect,
        .win_present_argb = hl_win_present_argb,
        .get_scale = hl_get_scale,
        .get_screen_size = hl_get_screen_size,
        .clipboard_set_text = hl_clipboard_set_text,
        .clipboard_get_text = hl_clipboard_get_text,
    };
}

void headless_display_destroy(HeadlessDisplay *d) {
    if (!d) return;
    free(d->clipboard);
    free(d);
}
