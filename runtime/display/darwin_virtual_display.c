#include "darwin_virtual_display.h"
#include "personality/darwin/windowserver.h"

#include <stdatomic.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if !defined(_WIN32) && !defined(__wasm__)
#include <pthread.h>
#include <unistd.h>
#endif

enum { VDISP_MAX_WINDOWS = 32 };

typedef struct {
    int in_use;
    int open;
    int is_popup;
    uint32_t host_win_id;
    int32_t width;
    int32_t height;
    int32_t popup_x;
    int32_t popup_y;
    double last_x;
    double last_y;
    uint32_t buttons_held;
    uint64_t frame_count;
    uint32_t minimize_count;
#if !defined(_WIN32) && !defined(__wasm__)
    uint8_t *e2e_bgra;
    uint32_t e2e_pw;
    uint32_t e2e_ph;
#endif
    char title[256];
} VirtualDisplayWindow;

typedef struct {
    atomic_flag lock;
    int attached;
    HostDisplayHal hal;
    VirtualDisplayWindow wins[VDISP_MAX_WINDOWS];
    HostDisplayCallbacks inner_cb;
    int has_inner_cb;
#if !defined(_WIN32) && !defined(__wasm__)
    int e2e_running;
    _Atomic int e2e_stop;
    pthread_t e2e_thread;
    char e2e_dir[256];
#endif
} VirtualDisplayState;

static VirtualDisplayState vdisp = {.lock = ATOMIC_FLAG_INIT};

static void vdisp_lock(void) {
    while (atomic_flag_test_and_set_explicit(&vdisp.lock, memory_order_acquire)) {}
}

static void vdisp_unlock(void) {
    atomic_flag_clear_explicit(&vdisp.lock, memory_order_release);
}

static uint32_t vdisp_host_win_id(uint32_t wid) {
    return wid ? (DARWIN_VDISP_WIN_BASE + wid) : DARWIN_VDISP_WIN_PRIMARY;
}

static VirtualDisplayWindow *vdisp_find_win_locked(uint32_t host_win_id, int create) {
    VirtualDisplayWindow *empty = NULL;
    for (size_t i = 0; i < VDISP_MAX_WINDOWS; ++i) {
        if (vdisp.wins[i].in_use) {
            if (vdisp.wins[i].host_win_id == host_win_id) return &vdisp.wins[i];
        } else if (!empty) {
            empty = &vdisp.wins[i];
        }
    }
    if (create && empty) {
        memset(empty, 0, sizeof(*empty));
        empty->in_use = 1;
        empty->host_win_id = host_win_id;
        return empty;
    }
    return NULL;
}

#if !defined(_WIN32) && !defined(__wasm__)
static void vdisp_e2e_maybe_start_locked(void);
#endif

static void vdisp_present_frame(void *ctx, uint32_t window_id, uint32_t surface_id,
                                uint32_t width, uint32_t height,
                                uint32_t bytes_per_row, uint32_t pixel_format,
                                int32_t scale, const void *pixels, size_t size) {
    (void)ctx;
    (void)surface_id;
    (void)pixel_format;
    if (!pixels || !width || !height) return;
    uint32_t stride = bytes_per_row ? bytes_per_row : width * 4u;
    if (stride < width * 4u || (size_t)height * stride > size) return;

    int32_t eff_scale = (scale >= 1 && scale <= 2) ? scale : 1;
    int32_t logical_w = (int32_t)(width / (uint32_t)eff_scale);
    int32_t logical_h = (int32_t)(height / (uint32_t)eff_scale);
    if (logical_w < 1) logical_w = (int32_t)width;
    if (logical_h < 1) logical_h = (int32_t)height;

    uint32_t host_win_id = vdisp_host_win_id(window_id);
    char title_buf[256] = "VMIA Virtual Desktop";

    uint32_t parent_wid = 0;
    int32_t px = 0, py = 0;
    int is_popup = window_id && kernel_darwin_windowserver_get_popup(window_id, &parent_wid, &px, &py) &&
                   parent_wid != 0 && parent_wid != window_id;

    vdisp_lock();
    if (!vdisp.attached || !vdisp.hal.win_present_argb) {
        vdisp_unlock();
        return;
    }
    HostDisplayHal hal = vdisp.hal;
    VirtualDisplayWindow *w = vdisp_find_win_locked(host_win_id, 1);
    if (!w) {
        vdisp_unlock();
        return;
    }
    int need_create = !w->open;
    int need_resize = w->open && (w->width != logical_w || w->height != logical_h);
    int need_reposition = w->open && is_popup && (w->popup_x != px || w->popup_y != py);
    if (need_create) {
        w->open = 1;
        w->is_popup = is_popup;
        w->width = logical_w;
        w->height = logical_h;
        w->popup_x = px;
        w->popup_y = py;
        if (w->title[0]) snprintf(title_buf, sizeof(title_buf), "%s", w->title);
    } else {
        if (need_resize) {
            w->width = logical_w;
            w->height = logical_h;
        }
        if (need_reposition) {
            w->popup_x = px;
            w->popup_y = py;
        }
    }
    ++w->frame_count;
#if !defined(_WIN32) && !defined(__wasm__)
    vdisp_e2e_maybe_start_locked();
    if (vdisp.e2e_running && width <= 3840 && height <= 2160) {
        size_t need = (size_t)width * (size_t)height * 4u;
        if (!w->e2e_bgra || w->e2e_pw != width || w->e2e_ph != height) {
            free(w->e2e_bgra);
            w->e2e_bgra = (uint8_t *)malloc(need);
            w->e2e_pw = w->e2e_bgra ? width : 0;
            w->e2e_ph = w->e2e_bgra ? height : 0;
        }
        if (w->e2e_bgra) {
            const uint8_t *src = (const uint8_t *)pixels;
            for (uint32_t row = 0; row < height; ++row) {
                memcpy(w->e2e_bgra + (size_t)row * width * 4u, src + (size_t)row * stride, (size_t)width * 4u);
            }
        }
    }
#endif
    vdisp_unlock();

    if (need_create && hal.win_create) {
        HostPopupPlacement popup = {0};
        if (is_popup) {
            popup.parent_id = vdisp_host_win_id(parent_wid);
            popup.x = px;
            popup.y = py;
        }
        HostWindowPolicy policy = {.native_resize = is_popup ? 0 : 1};
        // Guest macOS apps render their own native titlebar, traffic lights, and rounded alpha
        // corners; present them borderless so the host displays transparent rounded windows
        // without double titlebars on any HostDisplayHal (Cocoa, Wayland/X11, Win32, Wasm).
        (void)hal.win_create(hal.ctx, host_win_id, logical_w, logical_h,
                             title_buf, 1, popup, policy);
    } else {
        if (need_resize && hal.win_set_content_size)
            hal.win_set_content_size(hal.ctx, host_win_id, logical_w, logical_h);
        if (need_reposition && hal.win_set_position)
            hal.win_set_position(hal.ctx, host_win_id, px, py);
    }
    hal.win_present_argb(hal.ctx, host_win_id, pixels,
                         (int32_t)width, (int32_t)height, (int32_t)stride, eff_scale, 1);
}

static void vdisp_on_title(void *ctx, uint32_t wid, const char *title) {
    (void)ctx;
    if (!title) return;
    uint32_t host_win_id = vdisp_host_win_id(wid);
    vdisp_lock();
    VirtualDisplayWindow *w = vdisp_find_win_locked(host_win_id, 1);
    if (w) snprintf(w->title, sizeof(w->title), "%s", title);
    int is_open = vdisp.attached && w && w->open;
    HostDisplayHal hal = vdisp.hal;
    vdisp_unlock();
    if (is_open && hal.win_set_title) hal.win_set_title(hal.ctx, host_win_id, title);
}

static void vdisp_on_destroy(void *ctx, uint32_t wid) {
    (void)ctx;
    uint32_t host_win_id = vdisp_host_win_id(wid);
    vdisp_lock();
    VirtualDisplayWindow *w = vdisp_find_win_locked(host_win_id, 0);
    int was_open = vdisp.attached && w && w->open;
    HostDisplayHal hal = vdisp.hal;
    if (w) {
#if !defined(_WIN32) && !defined(__wasm__)
        free(w->e2e_bgra);
#endif
        memset(w, 0, sizeof(*w));
    }
    vdisp_unlock();
    if (was_open && hal.win_destroy) hal.win_destroy(hal.ctx, host_win_id);
}

static void vdisp_on_minimize(void *ctx, uint32_t wid) {
    (void)ctx;
    uint32_t host_win_id = vdisp_host_win_id(wid);
    vdisp_lock();
    VirtualDisplayWindow *w = vdisp_find_win_locked(host_win_id, 0);
    int is_open = vdisp.attached && w && w->open;
    if (w) ++w->minimize_count;
    HostDisplayHal hal = vdisp.hal;
    vdisp_unlock();
    if (is_open && hal.win_minimize) hal.win_minimize(hal.ctx, host_win_id);
}

static char *vdisp_clip_get(void *ctx, size_t *out_len) {
    (void)ctx;
    if (out_len) *out_len = 0;
    vdisp_lock();
    int attached = vdisp.attached;
    HostDisplayHal hal = vdisp.hal;
    vdisp_unlock();
    if (!attached || !hal.clipboard_get_text) return NULL;
    return hal.clipboard_get_text(hal.ctx, out_len);
}

static void vdisp_clip_set(void *ctx, const char *utf8, size_t len) {
    (void)ctx;
    vdisp_lock();
    int attached = vdisp.attached;
    HostDisplayHal hal = vdisp.hal;
    vdisp_unlock();
    if (attached && hal.clipboard_set_text)
        hal.clipboard_set_text(hal.ctx, utf8 ? utf8 : "", len);
}

#if !defined(_WIN32) && !defined(__wasm__)
static void cb_pointer_motion(void *ctx, uint32_t win_id, double x, double y, uint32_t time_ms);
static void cb_pointer_button(void *ctx, uint32_t win_id, uint32_t linux_button, uint32_t pressed, uint32_t time_ms);
static void cb_key(void *ctx, uint32_t win_id, uint32_t linux_keycode, uint32_t pressed,
                   uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t time_ms);
static void cb_scroll_phase(void *ctx, uint32_t win_id, double dx, double dy,
                            uint32_t phase, uint32_t momentum_phase, uint32_t time_ms);
static void cb_gesture_magnify(void *ctx, uint32_t win_id, double magnification, uint32_t phase, uint32_t time_ms);
static void cb_gesture_rotate(void *ctx, uint32_t win_id, double rotation, uint32_t phase, uint32_t time_ms);
static void cb_gesture_smart_magnify(void *ctx, uint32_t win_id, uint32_t time_ms);
static void cb_pointer_leave(void *ctx, uint32_t win_id);
static void cb_focus(void *ctx, uint32_t win_id, int focused);
static void cb_ime_commit(void *ctx, uint32_t win_id, const char *utf8);

static void *vdisp_e2e_thread_fn(void *arg) {
    (void)arg;
    char cmd_path[320], tmp_path[320], resp_path[320];
    snprintf(cmd_path, sizeof(cmd_path), "%s/cmd.txt", vdisp.e2e_dir);
    snprintf(tmp_path, sizeof(tmp_path), "%s/resp.tmp", vdisp.e2e_dir);
    snprintf(resp_path, sizeof(resp_path), "%s/resp.json", vdisp.e2e_dir);
    uint32_t t_ms = 1000;
    while (!atomic_load_explicit(&vdisp.e2e_stop, memory_order_acquire)) {
        FILE *f = fopen(cmd_path, "r");
        if (!f) {
            usleep(25000);
            continue;
        }
        char line[256] = {0};
        (void)fgets(line, sizeof(line), f);
        (void)fclose(f);
        unlink(cmd_path);

        FILE *out = fopen(tmp_path, "w");
        if (strncmp(line, "windows", 7) == 0) {
            if (out) {
                fprintf(out, "[");
                int first = 1;
                vdisp_lock();
                for (size_t i = 0; i < VDISP_MAX_WINDOWS; ++i) {
                    const VirtualDisplayWindow *w = &vdisp.wins[i];
                    if (!w->in_use || !w->open) continue;
                    if (!first) fprintf(out, ",");
                    first = 0;
                    uint32_t gwid = (w->host_win_id >= DARWIN_VDISP_WIN_BASE)
                                        ? (w->host_win_id - DARWIN_VDISP_WIN_BASE)
                                        : 0;
                    fprintf(out,
                            "{\"host_win_id\":%u,\"guest_wid\":%u,\"is_popup\":%d,"
                            "\"w\":%d,\"h\":%d,\"px\":%d,\"py\":%d,"
                            "\"frames\":%llu,\"minimizes\":%u}",
                            w->host_win_id, gwid, w->is_popup,
                            w->width, w->height, w->popup_x, w->popup_y,
                            (unsigned long long)w->frame_count, w->minimize_count);
                }
                vdisp_unlock();
                fprintf(out, "]\n");
            }
        } else if (strncmp(line, "click ", 6) == 0) {
            unsigned wid = 0;
            double x = 0.0, y = 0.0;
            if (sscanf(line + 6, "%u %lf %lf", &wid, &x, &y) == 3) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x, y, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_pointer_button(NULL, wid, DISPLAY_BTN_LEFT, 1, t_ms);
                usleep(60000);
                t_ms += 60;
                cb_pointer_button(NULL, wid, DISPLAY_BTN_LEFT, 0, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "rclick ", 7) == 0) {
            unsigned wid = 0;
            double x = 0.0, y = 0.0;
            if (sscanf(line + 7, "%u %lf %lf", &wid, &x, &y) == 3) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x, y, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_pointer_button(NULL, wid, DISPLAY_BTN_RIGHT, 1, t_ms);
                usleep(60000);
                t_ms += 60;
                cb_pointer_button(NULL, wid, DISPLAY_BTN_RIGHT, 0, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "dblclick ", 9) == 0) {
            unsigned wid = 0;
            double x = 0.0, y = 0.0;
            if (sscanf(line + 9, "%u %lf %lf", &wid, &x, &y) == 3) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x, y, t_ms);
                for (int k = 0; k < 2; ++k) {
                    usleep(20000);
                    t_ms += 20;
                    cb_pointer_button(NULL, wid, DISPLAY_BTN_LEFT, 1, t_ms);
                    usleep(40000);
                    t_ms += 40;
                    cb_pointer_button(NULL, wid, DISPLAY_BTN_LEFT, 0, t_ms);
                }
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "drag ", 5) == 0) {
            unsigned wid = 0;
            double x1 = 0.0, y1 = 0.0, x2 = 0.0, y2 = 0.0;
            if (sscanf(line + 5, "%u %lf %lf %lf %lf", &wid, &x1, &y1, &x2, &y2) == 5) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x1, y1, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_pointer_button(NULL, wid, DISPLAY_BTN_LEFT, 1, t_ms);
                for (int s = 1; s <= 6; ++s) {
                    usleep(20000);
                    t_ms += 20;
                    double f = (double)s / 6.0;
                    cb_pointer_motion(NULL, wid, x1 + (x2 - x1) * f, y1 + (y2 - y1) * f, t_ms);
                }
                usleep(20000);
                t_ms += 20;
                cb_pointer_button(NULL, wid, DISPLAY_BTN_LEFT, 0, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "scroll ", 7) == 0) {
            unsigned wid = 0;
            double x = 0.0, y = 0.0, dx = 0.0, dy = 0.0;
            if (sscanf(line + 7, "%u %lf %lf %lf %lf", &wid, &x, &y, &dx, &dy) == 5) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x, y, t_ms);
                usleep(15000);
                t_ms += 15;
                cb_scroll_phase(NULL, wid, dx * 0.25, dy * 0.25, 1u /* Began */, 0u, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_scroll_phase(NULL, wid, dx * 0.75, dy * 0.75, 4u /* Changed */, 0u, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_scroll_phase(NULL, wid, 0.0, 0.0, 8u /* Ended */, 0u, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "pinch ", 6) == 0) {
            unsigned wid = 0;
            double x = 0.0, y = 0.0, mag = 0.0;
            if (sscanf(line + 6, "%u %lf %lf %lf", &wid, &x, &y, &mag) == 4) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x, y, t_ms);
                usleep(15000);
                t_ms += 15;
                cb_gesture_magnify(NULL, wid, 0.0, 1u /* Began */, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_gesture_magnify(NULL, wid, mag, 4u /* Changed */, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_gesture_magnify(NULL, wid, 0.0, 8u /* Ended */, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "rotate ", 7) == 0) {
            unsigned wid = 0;
            double x = 0.0, y = 0.0, deg = 0.0;
            if (sscanf(line + 7, "%u %lf %lf %lf", &wid, &x, &y, &deg) == 4) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x, y, t_ms);
                usleep(15000);
                t_ms += 15;
                cb_gesture_rotate(NULL, wid, 0.0, 1u /* Began */, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_gesture_rotate(NULL, wid, deg, 4u /* Changed */, t_ms);
                usleep(20000);
                t_ms += 20;
                cb_gesture_rotate(NULL, wid, 0.0, 8u /* Ended */, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "smart_magnify ", 14) == 0) {
            unsigned wid = 0;
            double x = 0.0, y = 0.0;
            if (sscanf(line + 14, "%u %lf %lf", &wid, &x, &y) == 3) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x, y, t_ms);
                usleep(15000);
                t_ms += 15;
                cb_gesture_smart_magnify(NULL, wid, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "leave ", 6) == 0) {
            unsigned wid = 0;
            if (sscanf(line + 6, "%u", &wid) == 1) cb_pointer_leave(NULL, wid);
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "focus ", 6) == 0) {
            unsigned wid = 0;
            int foc = 1;
            if (sscanf(line + 6, "%u %d", &wid, &foc) == 2) cb_focus(NULL, wid, foc);
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "text ", 5) == 0) {
            unsigned wid = 0;
            int consumed = 0;
            if (sscanf(line + 5, "%u %n", &wid, &consumed) == 1 && consumed > 0) {
                char *txt = line + 5 + consumed;
                size_t tl = strlen(txt);
                while (tl > 0 && (txt[tl - 1] == '\n' || txt[tl - 1] == '\r')) txt[--tl] = '\0';
                if (tl > 0) cb_ime_commit(NULL, wid, txt);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "move ", 5) == 0) {
            unsigned wid = 0;
            double x = 0.0, y = 0.0;
            if (sscanf(line + 5, "%u %lf %lf", &wid, &x, &y) == 3) {
                t_ms += 20;
                cb_pointer_motion(NULL, wid, x, y, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "key ", 4) == 0) {
            unsigned wid = 0, kc = 0, mods = 0;
            if (sscanf(line + 4, "%u %u %u", &wid, &kc, &mods) >= 2) {
                t_ms += 20;
                cb_key(NULL, wid, kc, 1, mods, 0, 0, t_ms);
                usleep(40000);
                t_ms += 40;
                cb_key(NULL, wid, kc, 0, mods, 0, 0, t_ms);
            }
            if (out) fprintf(out, "{\"ok\":true}\n");
        } else if (strncmp(line, "shot ", 5) == 0) {
            unsigned wid = 0;
            char out_path[256] = {0};
            int ok = 0;
            if (sscanf(line + 5, "%u %255s", &wid, out_path) == 2 && out_path[0]) {
                uint8_t *copy = NULL;
                uint32_t pw = 0, ph = 0;
                vdisp_lock();
                VirtualDisplayWindow *w = vdisp_find_win_locked(wid, 0);
                if (w && w->e2e_bgra && w->e2e_pw > 0 && w->e2e_ph > 0) {
                    size_t sz = (size_t)w->e2e_pw * (size_t)w->e2e_ph * 4u;
                    copy = (uint8_t *)malloc(sz);
                    if (copy) {
                        memcpy(copy, w->e2e_bgra, sz);
                        pw = w->e2e_pw;
                        ph = w->e2e_ph;
                    }
                }
                vdisp_unlock();
                if (copy) {
                    size_t plen = strlen(out_path);
                    int want_pam = (plen >= 4 && strcmp(out_path + plen - 4, ".pam") == 0);
                    FILE *pf = fopen(out_path, "wb");
                    if (pf) {
                        size_t n = (size_t)pw * (size_t)ph;
                        if (want_pam) {
                            fprintf(pf, "P7\nWIDTH %u\nHEIGHT %u\nDEPTH 4\nMAXVAL 255\nTUPLTYPE RGB_ALPHA\nENDHDR\n",
                                    pw, ph);
                            uint8_t *rgba = (uint8_t *)malloc(n * 4u);
                            if (rgba) {
                                for (size_t i = 0; i < n; ++i) {
                                    uint8_t b = copy[i * 4u + 0u];
                                    uint8_t g = copy[i * 4u + 1u];
                                    uint8_t r = copy[i * 4u + 2u];
                                    uint8_t a = copy[i * 4u + 3u];
                                    if (a > 0 && a < 255) {
                                        unsigned ur = ((unsigned)r * 255u + a / 2u) / a;
                                        unsigned ug = ((unsigned)g * 255u + a / 2u) / a;
                                        unsigned ub = ((unsigned)b * 255u + a / 2u) / a;
                                        r = ur > 255u ? 255u : (uint8_t)ur;
                                        g = ug > 255u ? 255u : (uint8_t)ug;
                                        b = ub > 255u ? 255u : (uint8_t)ub;
                                    }
                                    rgba[i * 4u + 0u] = r;
                                    rgba[i * 4u + 1u] = g;
                                    rgba[i * 4u + 2u] = b;
                                    rgba[i * 4u + 3u] = a;
                                }
                                (void)fwrite(rgba, 1, n * 4u, pf);
                                free(rgba);
                                ok = 1;
                            }
                        } else {
                            fprintf(pf, "P6\n%u %u\n255\n", pw, ph);
                            uint8_t *rgb = (uint8_t *)malloc(n * 3u);
                            if (rgb) {
                                for (size_t i = 0; i < n; ++i) {
                                    rgb[i * 3u + 0u] = copy[i * 4u + 2u]; // R
                                    rgb[i * 3u + 1u] = copy[i * 4u + 1u]; // G
                                    rgb[i * 3u + 2u] = copy[i * 4u + 0u]; // B
                                }
                                (void)fwrite(rgb, 1, n * 3u, pf);
                                free(rgb);
                                ok = 1;
                            }
                        }
                        (void)fclose(pf);
                    }
                    free(copy);
                }
            }
            if (out) fprintf(out, "{\"ok\":%s}\n", ok ? "true" : "false");
        } else {
            if (out) fprintf(out, "{\"ok\":false}\n");
        }
        if (out) {
            (void)fclose(out);
            (void)rename(tmp_path, resp_path);
        }
    }
    return NULL;
}

static void vdisp_e2e_maybe_start_locked(void) {
    if (vdisp.e2e_running) return;
    const char *e2e = kernel_darwin_windowserver_e2e_dir();
    if (!e2e || !*e2e) return;
    snprintf(vdisp.e2e_dir, sizeof(vdisp.e2e_dir), "%s", e2e);
    atomic_store_explicit(&vdisp.e2e_stop, 0, memory_order_release);
    if (pthread_create(&vdisp.e2e_thread, NULL, vdisp_e2e_thread_fn, NULL) == 0) {
        vdisp.e2e_running = 1;
    }
}
#endif

void darwin_virtual_display_attach(const HostDisplayHal *hal) {
    if (!hal) return;
    int32_t scale = hal->get_scale ? hal->get_scale(hal->ctx) : 1;
    if (scale < 1) scale = 1;
    if (scale > 2) scale = 2;
    vdisp_lock();
    vdisp.hal = *hal;
    vdisp.attached = 1;
    memset(vdisp.wins, 0, sizeof(vdisp.wins));
    vdisp_unlock();
    kernel_darwin_windowserver_set_scale(scale);
    kernel_darwin_windowserver_set_sink(vdisp_present_frame, NULL);
    DarwinVirtualWindowOps wops = {
        .ctx = NULL,
        .on_title = vdisp_on_title,
        .on_destroy = vdisp_on_destroy,
        .on_minimize = vdisp_on_minimize,
    };
    kernel_darwin_windowserver_set_window_ops(&wops);
    DarwinVirtualClipboardOps cops = {
        .ctx = NULL,
        .get_text = vdisp_clip_get,
        .set_text = vdisp_clip_set,
    };
    kernel_darwin_windowserver_set_clipboard_ops(&cops);
#if !defined(_WIN32) && !defined(__wasm__)
    vdisp_lock();
    vdisp_e2e_maybe_start_locked();
    vdisp_unlock();
#endif
}

void darwin_virtual_display_detach(void) {
#if !defined(_WIN32) && !defined(__wasm__)
    if (vdisp.e2e_running) {
        atomic_store_explicit(&vdisp.e2e_stop, 1, memory_order_release);
        pthread_join(vdisp.e2e_thread, NULL);
        vdisp.e2e_running = 0;
    }
#endif
    kernel_darwin_windowserver_set_sink(NULL, NULL);
    kernel_darwin_windowserver_set_window_ops(NULL);
    kernel_darwin_windowserver_set_clipboard_ops(NULL);
    uint32_t to_destroy[VDISP_MAX_WINDOWS];
    size_t n_destroy = 0;
    vdisp_lock();
    HostDisplayHal hal = vdisp.hal;
    if (vdisp.attached) {
        for (size_t i = 0; i < VDISP_MAX_WINDOWS; ++i) {
            if (vdisp.wins[i].in_use && vdisp.wins[i].open)
                to_destroy[n_destroy++] = vdisp.wins[i].host_win_id;
#if !defined(_WIN32) && !defined(__wasm__)
            free(vdisp.wins[i].e2e_bgra);
            vdisp.wins[i].e2e_bgra = NULL;
#endif
        }
    }
    vdisp.attached = 0;
    vdisp.has_inner_cb = 0;
    memset(vdisp.wins, 0, sizeof(vdisp.wins));
    memset(&vdisp.hal, 0, sizeof(vdisp.hal));
    memset(&vdisp.inner_cb, 0, sizeof(vdisp.inner_cb));
    vdisp_unlock();
    if (hal.win_destroy) {
        for (size_t i = 0; i < n_destroy; ++i) hal.win_destroy(hal.ctx, to_destroy[i]);
    }
}

uint32_t darwin_virtual_display_linux_key_to_macos(uint32_t k) {
    switch (k) {
    case 1: return 0x35;   // KEY_ESC -> kVK_Escape
    case 2: return 0x12;   // KEY_1 -> kVK_ANSI_1
    case 3: return 0x13;   // KEY_2 -> kVK_ANSI_2
    case 4: return 0x14;   // KEY_3 -> kVK_ANSI_3
    case 5: return 0x15;   // KEY_4 -> kVK_ANSI_4
    case 6: return 0x17;   // KEY_5 -> kVK_ANSI_5
    case 7: return 0x16;   // KEY_6 -> kVK_ANSI_6
    case 8: return 0x1a;   // KEY_7 -> kVK_ANSI_7
    case 9: return 0x1c;   // KEY_8 -> kVK_ANSI_8
    case 10: return 0x19;  // KEY_9 -> kVK_ANSI_9
    case 11: return 0x1d;  // KEY_0 -> kVK_ANSI_0
    case 12: return 0x1b;  // KEY_MINUS
    case 13: return 0x18;  // KEY_EQUAL
    case 14: return 0x33;  // KEY_BACKSPACE -> kVK_Delete
    case 15: return 0x30;  // KEY_TAB -> kVK_Tab
    case 16: return 0x0c;  // KEY_Q
    case 17: return 0x0d;  // KEY_W
    case 18: return 0x0e;  // KEY_E
    case 19: return 0x0f;  // KEY_R
    case 20: return 0x11;  // KEY_T
    case 21: return 0x10;  // KEY_Y
    case 22: return 0x20;  // KEY_U
    case 23: return 0x22;  // KEY_I
    case 24: return 0x1f;  // KEY_O
    case 25: return 0x23;  // KEY_P
    case 26: return 0x21;  // KEY_LEFTBRACE
    case 27: return 0x1e;  // KEY_RIGHTBRACE
    case 28: return 0x24;  // KEY_ENTER -> kVK_Return
    case 29: return 0x3b;  // KEY_LEFTCTRL -> kVK_Control
    case 30: return 0x00;  // KEY_A
    case 31: return 0x01;  // KEY_S
    case 32: return 0x02;  // KEY_D
    case 33: return 0x03;  // KEY_F
    case 34: return 0x05;  // KEY_G
    case 35: return 0x04;  // KEY_H
    case 36: return 0x26;  // KEY_J
    case 37: return 0x28;  // KEY_K
    case 38: return 0x25;  // KEY_L
    case 39: return 0x29;  // KEY_SEMICOLON
    case 40: return 0x27;  // KEY_APOSTROPHE
    case 41: return 0x32;  // KEY_GRAVE
    case 42: return 0x38;  // KEY_LEFTSHIFT -> kVK_Shift
    case 43: return 0x2a;  // KEY_BACKSLASH
    case 44: return 0x06;  // KEY_Z
    case 45: return 0x07;  // KEY_X
    case 46: return 0x08;  // KEY_C
    case 47: return 0x09;  // KEY_V
    case 48: return 0x0b;  // KEY_B
    case 49: return 0x2d;  // KEY_N
    case 50: return 0x2e;  // KEY_M
    case 51: return 0x2b;  // KEY_COMMA
    case 52: return 0x2f;  // KEY_DOT
    case 53: return 0x2c;  // KEY_SLASH
    case 54: return 0x3c;  // KEY_RIGHTSHIFT -> kVK_RightShift
    case 55: return 0x43;  // KEY_KPASTERISK -> kVK_ANSI_KeypadMultiply
    case 56: return 0x3a;  // KEY_LEFTALT -> kVK_Option
    case 57: return 0x31;  // KEY_SPACE -> kVK_Space
    case 58: return 0x39;  // KEY_CAPSLOCK -> kVK_CapsLock
    case 59: return 0x7a;  // KEY_F1
    case 60: return 0x78;  // KEY_F2
    case 61: return 0x63;  // KEY_F3
    case 62: return 0x76;  // KEY_F4
    case 63: return 0x60;  // KEY_F5
    case 64: return 0x61;  // KEY_F6
    case 65: return 0x62;  // KEY_F7
    case 66: return 0x64;  // KEY_F8
    case 67: return 0x65;  // KEY_F9
    case 68: return 0x6d;  // KEY_F10
    case 71: return 0x59;  // KEY_KP7 -> kVK_ANSI_Keypad7
    case 72: return 0x5b;  // KEY_KP8 -> kVK_ANSI_Keypad8
    case 73: return 0x5c;  // KEY_KP9 -> kVK_ANSI_Keypad9
    case 74: return 0x4e;  // KEY_KPMINUS -> kVK_ANSI_KeypadMinus
    case 75: return 0x56;  // KEY_KP4 -> kVK_ANSI_Keypad4
    case 76: return 0x57;  // KEY_KP5 -> kVK_ANSI_Keypad5
    case 77: return 0x58;  // KEY_KP6 -> kVK_ANSI_Keypad6
    case 78: return 0x45;  // KEY_KPPLUS -> kVK_ANSI_KeypadPlus
    case 79: return 0x53;  // KEY_KP1 -> kVK_ANSI_Keypad1
    case 80: return 0x54;  // KEY_KP2 -> kVK_ANSI_Keypad2
    case 81: return 0x55;  // KEY_KP3 -> kVK_ANSI_Keypad3
    case 82: return 0x52;  // KEY_KP0 -> kVK_ANSI_Keypad0
    case 83: return 0x41;  // KEY_KPDOT -> kVK_ANSI_KeypadDecimal
    case 87: return 0x67;  // KEY_F11
    case 88: return 0x6f;  // KEY_F12
    case 96: return 0x4c;  // KEY_KPENTER -> kVK_ANSI_KeypadEnter
    case 97: return 0x3e;  // KEY_RIGHTCTRL -> kVK_RightControl
    case 98: return 0x4b;  // KEY_KPSLASH -> kVK_ANSI_KeypadDivide
    case 100: return 0x3d; // KEY_RIGHTALT -> kVK_RightOption
    case 102: return 0x73; // KEY_HOME
    case 103: return 0x7e; // KEY_UP -> kVK_UpArrow
    case 104: return 0x74; // KEY_PAGEUP
    case 105: return 0x7b; // KEY_LEFT -> kVK_LeftArrow
    case 106: return 0x7c; // KEY_RIGHT -> kVK_RightArrow
    case 107: return 0x77; // KEY_END
    case 108: return 0x7d; // KEY_DOWN -> kVK_DownArrow
    case 109: return 0x79; // KEY_PAGEDOWN
    case 111: return 0x75; // KEY_DELETE -> kVK_ForwardDelete
    case 117: return 0x51; // KEY_KPEQUAL -> kVK_ANSI_KeypadEquals
    case 125: return 0x37; // KEY_LEFTMETA -> kVK_Command
    case 126: return 0x36; // KEY_RIGHTMETA -> kVK_RightCommand
    default: return 0xff;
    }
}

static int is_vdisp_win(uint32_t win_id) {
    return win_id >= DARWIN_VDISP_WIN_BASE && win_id < 0x70000000u;
}

static void cb_pointer_motion(void *ctx, uint32_t win_id, double x, double y, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        uint32_t held = 0;
        int same_pos = 0;
        vdisp_lock();
        VirtualDisplayWindow *w = vdisp_find_win_locked(win_id, 1);
        if (w) {
            same_pos = (w->last_x == x && w->last_y == y);
            w->last_x = x;
            w->last_y = y;
            held = w->buttons_held;
        }
        vdisp_unlock();
        if (held && same_pos) return; // avoid spurious 0px MOUSE_DRAG emitted before mouseUp
        DarwinVirtualEvent ev = {
            .kind = held ? DARWIN_VEV_MOUSE_DRAG : DARWIN_VEV_MOUSE_MOVE,
            .win_id = win_id,
            .x = x,
            .y = y,
            .button = (held & 1u) ? 0u : ((held & 2u) ? 1u : ((held & 4u) ? 2u : 0u)),
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_motion)
        vdisp.inner_cb.on_pointer_motion(vdisp.inner_cb.ctx, win_id, x, y, time_ms);
}

static void cb_pointer_button(void *ctx, uint32_t win_id, uint32_t linux_button, uint32_t pressed, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        uint32_t btn = 0;
        if (linux_button == DISPLAY_BTN_RIGHT) btn = 1;
        else if (linux_button == DISPLAY_BTN_MIDDLE) btn = 2;
        double x = 0.0, y = 0.0;
        vdisp_lock();
        VirtualDisplayWindow *w = vdisp_find_win_locked(win_id, 1);
        if (w) {
            x = w->last_x;
            y = w->last_y;
            if (pressed) w->buttons_held |= (1u << btn);
            else w->buttons_held &= ~(1u << btn);
        }
        vdisp_unlock();
        DarwinVirtualEvent ev = {
            .kind = pressed ? DARWIN_VEV_MOUSE_DOWN : DARWIN_VEV_MOUSE_UP,
            .win_id = win_id,
            .x = x,
            .y = y,
            .button = btn,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_button)
        vdisp.inner_cb.on_pointer_button(vdisp.inner_cb.ctx, win_id, linux_button, pressed, time_ms);
}

static void cb_pointer_axis(void *ctx, uint32_t win_id, uint32_t axis, double value, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        double x = 0.0, y = 0.0;
        vdisp_lock();
        VirtualDisplayWindow *w = vdisp_find_win_locked(win_id, 0);
        if (w) {
            x = w->last_x;
            y = w->last_y;
        }
        vdisp_unlock();
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_SCROLL,
            .win_id = win_id,
            .x = x,
            .y = y,
            .scroll_x = (axis == DISPLAY_AXIS_HORIZONTAL) ? value : 0.0,
            .scroll_y = (axis == DISPLAY_AXIS_VERTICAL) ? value : 0.0,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_axis)
        vdisp.inner_cb.on_pointer_axis(vdisp.inner_cb.ctx, win_id, axis, value, time_ms);
}

static void cb_pointer_leave(void *ctx, uint32_t win_id) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_MOUSE_MOVE,
            .win_id = win_id,
            .x = -1.0,
            .y = -1.0,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_leave)
        vdisp.inner_cb.on_pointer_leave(vdisp.inner_cb.ctx, win_id);
}

static void cb_key(void *ctx, uint32_t win_id, uint32_t linux_keycode, uint32_t pressed,
                   uint32_t mods_depressed, uint32_t mods_latched, uint32_t mods_locked, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = pressed ? DARWIN_VEV_KEY_DOWN : DARWIN_VEV_KEY_UP,
            .win_id = win_id,
            .keycode = darwin_virtual_display_linux_key_to_macos(linux_keycode),
            .modifiers = mods_depressed | mods_latched | mods_locked,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_key)
        vdisp.inner_cb.on_key(vdisp.inner_cb.ctx, win_id, linux_keycode, pressed,
                              mods_depressed, mods_latched, mods_locked, time_ms);
}

static void cb_ime_preedit(void *ctx, uint32_t win_id, const char *utf8, int32_t cursor_begin, int32_t cursor_end) {
    (void)ctx;
    if (is_vdisp_win(win_id)) return;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_ime_preedit)
        vdisp.inner_cb.on_ime_preedit(vdisp.inner_cb.ctx, win_id, utf8, cursor_begin, cursor_end);
}

static void cb_ime_commit(void *ctx, uint32_t win_id, const char *utf8) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        if (!utf8 || !*utf8) return;
        const unsigned char *p = (const unsigned char *)utf8;
        while (*p) {
            uint32_t cp = 0;
            if (p[0] < 0x80u) {
                cp = p[0];
                p += 1;
            } else if ((p[0] & 0xe0u) == 0xc0u && (p[1] & 0xc0u) == 0x80u) {
                cp = ((uint32_t)(p[0] & 0x1fu) << 6) | (p[1] & 0x3fu);
                p += 2;
            } else if ((p[0] & 0xf0u) == 0xe0u && (p[1] & 0xc0u) == 0x80u && (p[2] & 0xc0u) == 0x80u) {
                cp = ((uint32_t)(p[0] & 0x0fu) << 12) | ((uint32_t)(p[1] & 0x3fu) << 6) | (p[2] & 0x3fu);
                p += 3;
            } else if ((p[0] & 0xf8u) == 0xf0u && (p[1] & 0xc0u) == 0x80u &&
                       (p[2] & 0xc0u) == 0x80u && (p[3] & 0xc0u) == 0x80u) {
                cp = ((uint32_t)(p[0] & 0x07u) << 18) | ((uint32_t)(p[1] & 0x3fu) << 12) |
                     ((uint32_t)(p[2] & 0x3fu) << 6) | (p[3] & 0x3fu);
                p += 4;
            } else {
                p += 1;
                continue;
            }
            if (cp > 0 && cp <= 0xffffu) {
                DarwinVirtualEvent ev = {
                    .kind = DARWIN_VEV_TEXT_INPUT,
                    .win_id = win_id,
                    .unicode = cp,
                };
                kernel_darwin_windowserver_push_event(&ev);
            }
        }
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_ime_commit)
        vdisp.inner_cb.on_ime_commit(vdisp.inner_cb.ctx, win_id, utf8);
}

static void cb_focus(void *ctx, uint32_t win_id, int focused) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_FOCUS,
            .win_id = win_id,
            .focused = focused,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_focus)
        vdisp.inner_cb.on_focus(vdisp.inner_cb.ctx, win_id, focused);
}

static void cb_minimized(void *ctx, uint32_t win_id, int minimized) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_FOCUS,
            .win_id = win_id,
            .focused = minimized ? 0 : 1,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_minimized)
        vdisp.inner_cb.on_minimized(vdisp.inner_cb.ctx, win_id, minimized);
}

static void cb_configure(void *ctx, uint32_t win_id, int32_t width, int32_t height, int maximized, int resizing) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        if (width > 0 && height > 0) {
            vdisp_lock();
            VirtualDisplayWindow *w = vdisp_find_win_locked(win_id, 0);
            if (w) {
                w->width = width;
                w->height = height;
            }
            vdisp_unlock();
            DarwinVirtualEvent ev = {
                .kind = DARWIN_VEV_WINDOW_RESIZE,
                .win_id = win_id,
                .x = (double)width,
                .y = (double)height,
                .focused = resizing ? 1 : 0,
            };
            kernel_darwin_windowserver_push_event(&ev);
        }
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_configure)
        vdisp.inner_cb.on_configure(vdisp.inner_cb.ctx, win_id, width, height, maximized, resizing);
}

static void cb_close(void *ctx, uint32_t win_id) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_WINDOW_CLOSE,
            .win_id = win_id,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_close)
        vdisp.inner_cb.on_close(vdisp.inner_cb.ctx, win_id);
}

static void cb_clipboard_changed(void *ctx) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_clipboard_changed)
        vdisp.inner_cb.on_clipboard_changed(vdisp.inner_cb.ctx);
}

static void cb_scroll_phase(void *ctx, uint32_t win_id, double dx, double dy,
                            uint32_t phase, uint32_t momentum_phase, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        double x = 0.0, y = 0.0;
        vdisp_lock();
        VirtualDisplayWindow *w = vdisp_find_win_locked(win_id, 0);
        if (w) {
            x = w->last_x;
            y = w->last_y;
        }
        vdisp_unlock();
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_SCROLL,
            .win_id = win_id,
            .x = x,
            .y = y,
            .scroll_x = dx,
            .scroll_y = dy,
            .scroll_phase = phase,
            .momentum_phase = momentum_phase,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_scroll_phase) {
        vdisp.inner_cb.on_scroll_phase(vdisp.inner_cb.ctx, win_id, dx, dy, phase, momentum_phase, time_ms);
    } else if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_axis) {
        if (dy != 0.0) vdisp.inner_cb.on_pointer_axis(vdisp.inner_cb.ctx, win_id, DISPLAY_AXIS_VERTICAL, dy, time_ms);
        if (dx != 0.0) vdisp.inner_cb.on_pointer_axis(vdisp.inner_cb.ctx, win_id, DISPLAY_AXIS_HORIZONTAL, dx, time_ms);
    }
}

static void cb_gesture_magnify(void *ctx, uint32_t win_id, double magnification, uint32_t phase, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        double x = 0.0, y = 0.0;
        vdisp_lock();
        VirtualDisplayWindow *w = vdisp_find_win_locked(win_id, 0);
        if (w) { x = w->last_x; y = w->last_y; }
        vdisp_unlock();
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_MAGNIFY,
            .win_id = win_id,
            .x = x,
            .y = y,
            .dx = magnification,
            .scroll_phase = phase,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_gesture_magnify)
        vdisp.inner_cb.on_gesture_magnify(vdisp.inner_cb.ctx, win_id, magnification, phase, time_ms);
}

static void cb_gesture_rotate(void *ctx, uint32_t win_id, double rotation, uint32_t phase, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        double x = 0.0, y = 0.0;
        vdisp_lock();
        VirtualDisplayWindow *w = vdisp_find_win_locked(win_id, 0);
        if (w) { x = w->last_x; y = w->last_y; }
        vdisp_unlock();
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_ROTATE,
            .win_id = win_id,
            .x = x,
            .y = y,
            .dx = rotation,
            .scroll_phase = phase,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_gesture_rotate)
        vdisp.inner_cb.on_gesture_rotate(vdisp.inner_cb.ctx, win_id, rotation, phase, time_ms);
}

static void cb_gesture_smart_magnify(void *ctx, uint32_t win_id, uint32_t time_ms) {
    (void)ctx;
    if (is_vdisp_win(win_id)) {
        double x = 0.0, y = 0.0;
        vdisp_lock();
        VirtualDisplayWindow *w = vdisp_find_win_locked(win_id, 0);
        if (w) { x = w->last_x; y = w->last_y; }
        vdisp_unlock();
        DarwinVirtualEvent ev = {
            .kind = DARWIN_VEV_SMART_MAGNIFY,
            .win_id = win_id,
            .x = x,
            .y = y,
            .time_ms = time_ms,
        };
        kernel_darwin_windowserver_push_event(&ev);
        return;
    }
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_gesture_smart_magnify)
        vdisp.inner_cb.on_gesture_smart_magnify(vdisp.inner_cb.ctx, win_id, time_ms);
}

static void cb_pointer_relative(void *ctx, uint32_t win_id, double dx, double dy, uint32_t time_ms) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_relative)
        vdisp.inner_cb.on_pointer_relative(vdisp.inner_cb.ctx, win_id, dx, dy, time_ms);
}

static void cb_pointer_locked(void *ctx, uint32_t win_id, int held) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_pointer_locked)
        vdisp.inner_cb.on_pointer_locked(vdisp.inner_cb.ctx, win_id, held);
}

static void cb_scroll_precise(void *ctx, uint32_t win_id, double dx, double dy, uint32_t phase,
                              uint32_t momentum_phase, int is_precise, uint32_t time_ms) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_scroll_precise)
        vdisp.inner_cb.on_scroll_precise(vdisp.inner_cb.ctx, win_id, dx, dy, phase, momentum_phase,
                                         is_precise, time_ms);
}

static void cb_gesture(void *ctx, uint32_t win_id, uint32_t kind, double value, uint32_t mask,
                       uint32_t phase, uint32_t time_ms) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_gesture)
        vdisp.inner_cb.on_gesture(vdisp.inner_cb.ctx, win_id, kind, value, mask, phase, time_ms);
}

static void cb_consumer_key(void *ctx, uint32_t win_id, uint16_t usage_page, uint16_t usage,
                            uint32_t pressed, uint32_t time_ms) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_consumer_key)
        vdisp.inner_cb.on_consumer_key(vdisp.inner_cb.ctx, win_id, usage_page, usage, pressed, time_ms);
}

static void cb_touch(void *ctx, uint32_t win_id, uint32_t touch_id, uint32_t phase, double x, double y,
                     uint32_t time_ms) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_touch)
        vdisp.inner_cb.on_touch(vdisp.inner_cb.ctx, win_id, touch_id, phase, x, y, time_ms);
}

static void cb_drop_files(void *ctx, uint32_t win_id, double x, double y, const char *uri_list) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_drop_files)
        vdisp.inner_cb.on_drop_files(vdisp.inner_cb.ctx, win_id, x, y, uri_list);
}

static void cb_scale_changed(void *ctx, int32_t scale, int32_t width, int32_t height) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_scale_changed)
        vdisp.inner_cb.on_scale_changed(vdisp.inner_cb.ctx, scale, width, height);
}

static void cb_webview_event(void *ctx, const char *json, size_t len) {
    (void)ctx;
    if (vdisp.has_inner_cb && vdisp.inner_cb.on_webview_event)
        vdisp.inner_cb.on_webview_event(vdisp.inner_cb.ctx, json, len);
}

void darwin_virtual_display_wrap_callbacks(const HostDisplayCallbacks *inner, HostDisplayCallbacks *out) {
    if (!out) return;
    vdisp_lock();
    if (inner) {
        vdisp.inner_cb = *inner;
        vdisp.has_inner_cb = 1;
    } else {
        memset(&vdisp.inner_cb, 0, sizeof(vdisp.inner_cb));
        vdisp.has_inner_cb = 0;
    }
    vdisp_unlock();
    *out = (HostDisplayCallbacks){
        .ctx = NULL,
        .on_pointer_motion = cb_pointer_motion,
        .on_pointer_relative = cb_pointer_relative,
        .on_pointer_locked = cb_pointer_locked,
        .on_pointer_button = cb_pointer_button,
        .on_pointer_axis = cb_pointer_axis,
        .on_scroll_precise = cb_scroll_precise,
        .on_gesture = cb_gesture,
        .on_consumer_key = cb_consumer_key,
        .on_pointer_leave = cb_pointer_leave,
        .on_touch = cb_touch,
        .on_key = cb_key,
        .on_ime_preedit = cb_ime_preedit,
        .on_ime_commit = cb_ime_commit,
        .on_focus = cb_focus,
        .on_minimized = cb_minimized,
        .on_configure = cb_configure,
        .on_close = cb_close,
        .on_clipboard_changed = cb_clipboard_changed,
        .on_scroll_phase = cb_scroll_phase,
        .on_gesture_magnify = cb_gesture_magnify,
        .on_gesture_rotate = cb_gesture_rotate,
        .on_gesture_smart_magnify = cb_gesture_smart_magnify,
        .on_drop_files = cb_drop_files,
        .on_scale_changed = cb_scale_changed,
        .on_webview_event = cb_webview_event,
    };
}
