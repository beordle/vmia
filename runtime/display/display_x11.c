#include "display_x11.h"

#include <dlfcn.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Minimal X11 ABI definitions (avoids requiring X11 development headers at build time).
typedef unsigned long XID;
typedef XID XWindow;
typedef unsigned long XAtom;
typedef void *XGC;
typedef void *XVisual;
typedef struct XDisplay XDisplay;

typedef struct {
    int width, height;
    int xoffset;
    int format;
    char *data;
    int byte_order;
    int bitmap_unit;
    int bitmap_bit_order;
    int bitmap_pad;
    int depth;
    int bytes_per_line;
    int bits_per_pixel;
    unsigned long red_mask, green_mask, blue_mask;
    void *obdata;
    struct {
        void *create_image;
        int (*destroy_image)(void *);
        unsigned long (*get_pixel)(void *, int, int);
        int (*put_pixel)(void *, int, int, unsigned long);
        void *(*sub_image)(void *, int, int, unsigned int, unsigned int);
        int (*add_pixel)(void *, long);
    } f;
} XImageMini;

typedef union {
    int type;
    struct {
        int type;
        unsigned long serial;
        int send_event;
        XDisplay *display;
        XWindow window;
    } xany;
    struct {
        int type;
        unsigned long serial;
        int send_event;
        XDisplay *display;
        XWindow window, root, subwindow;
        unsigned long time;
        int x, y, x_root, y_root;
        unsigned int state;
        unsigned int keycode;
        int same_screen;
    } xkey;
    struct {
        int type;
        unsigned long serial;
        int send_event;
        XDisplay *display;
        XWindow window, root, subwindow;
        unsigned long time;
        int x, y, x_root, y_root;
        unsigned int state;
        unsigned int button;
        int same_screen;
    } xbutton;
    struct {
        int type;
        unsigned long serial;
        int send_event;
        XDisplay *display;
        XWindow window, root, subwindow;
        unsigned long time;
        int x, y, x_root, y_root;
        unsigned int state;
        char is_hint;
        int same_screen;
    } xmotion;
    struct {
        int type;
        unsigned long serial;
        int send_event;
        XDisplay *display;
        XWindow event, window;
        int x, y, width, height, border_width;
        XWindow above;
        int override_redirect;
    } xconfigure;
    struct {
        int type;
        unsigned long serial;
        int send_event;
        XDisplay *display;
        XWindow window;
        XAtom message_type;
        int format;
        union {
            char b[20];
            short s[10];
            long l[5];
        } data;
    } xclient;
    long pad[24];
} XEventMini;

enum {
    X_KEY_PRESS = 2,
    X_KEY_RELEASE = 3,
    X_BUTTON_PRESS = 4,
    X_BUTTON_RELEASE = 5,
    X_MOTION_NOTIFY = 6,
    X_FOCUS_IN = 9,
    X_FOCUS_OUT = 10,
    X_CONFIGURE_NOTIFY = 22,
    X_CLIENT_MESSAGE = 33,
    X_ZPIXMAP = 2,
    X_EVENT_MASK = (1L << 0) | (1L << 1) | (1L << 2) | (1L << 3) | (1L << 6) | (1L << 17) | (1L << 21),
    X11_MAX_WINDOWS = 32,
};

typedef struct {
    int used;
    uint32_t id;
    XWindow win;
    XGC gc;
    int32_t width, height;
} X11Win;

struct X11Display {
    void *lib;
    XDisplay *dpy;
    int screen;
    XWindow root;
    XVisual *visual;
    int depth;
    XAtom wm_delete;
    pthread_mutex_t lock;
    HostDisplayCallbacks cb;
    X11Win wins[X11_MAX_WINDOWS];

    XDisplay *(*XOpenDisplay)(const char *);
    int (*XCloseDisplay)(XDisplay *);
    int (*XDefaultScreen)(XDisplay *);
    XWindow (*XRootWindow)(XDisplay *, int);
    XVisual *(*XDefaultVisual)(XDisplay *, int);
    int (*XDefaultDepth)(XDisplay *, int);
    int (*XDisplayWidth)(XDisplay *, int);
    int (*XDisplayHeight)(XDisplay *, int);
    XWindow (*XCreateSimpleWindow)(XDisplay *, XWindow, int, int, unsigned int, unsigned int, unsigned int,
                                   unsigned long, unsigned long);
    int (*XDestroyWindow)(XDisplay *, XWindow);
    int (*XMapWindow)(XDisplay *, XWindow);
    int (*XIconifyWindow)(XDisplay *, XWindow, int);
    int (*XSelectInput)(XDisplay *, XWindow, long);
    int (*XStoreName)(XDisplay *, XWindow, const char *);
    int (*XResizeWindow)(XDisplay *, XWindow, unsigned int, unsigned int);
    XGC (*XCreateGC)(XDisplay *, XWindow, unsigned long, void *);
    int (*XFreeGC)(XDisplay *, XGC);
    XImageMini *(*XCreateImage)(XDisplay *, XVisual *, unsigned int, int, int, char *, unsigned int,
                                unsigned int, int, int);
    int (*XPutImage)(XDisplay *, XWindow, XGC, XImageMini *, int, int, int, int, unsigned int, unsigned int);
    int (*XFlush)(XDisplay *);
    int (*XPending)(XDisplay *);
    int (*XNextEvent)(XDisplay *, XEventMini *);
    XAtom (*XInternAtom)(XDisplay *, const char *, int);
    int (*XSetWMProtocols)(XDisplay *, XWindow, XAtom *, int);
};

static X11Win *find_by_id(X11Display *d, uint32_t id) {
    for (int i = 0; i < X11_MAX_WINDOWS; ++i)
        if (d->wins[i].used && d->wins[i].id == id) return &d->wins[i];
    return NULL;
}

static X11Win *find_by_xwin(X11Display *d, XWindow w) {
    for (int i = 0; i < X11_MAX_WINDOWS; ++i)
        if (d->wins[i].used && d->wins[i].win == w) return &d->wins[i];
    return NULL;
}

static int x11_win_create(void *ctx, uint32_t win_id, int32_t width, int32_t height,
                          const char *title, int borderless, HostPopupPlacement popup, HostWindowPolicy policy) {
    X11Display *d = ctx;
    (void)borderless;
    (void)popup;
    (void)policy;
    if (width <= 0) width = 640;
    if (height <= 0) height = 480;
    pthread_mutex_lock(&d->lock);
    X11Win *slot = NULL;
    for (int i = 0; i < X11_MAX_WINDOWS; ++i) {
        if (!d->wins[i].used) {
            slot = &d->wins[i];
            break;
        }
    }
    if (!slot) {
        pthread_mutex_unlock(&d->lock);
        return -1;
    }
    XWindow w = d->XCreateSimpleWindow(d->dpy, d->root, 0, 0, (unsigned int)width, (unsigned int)height, 0, 0, 0);
    if (!w) {
        pthread_mutex_unlock(&d->lock);
        return -1;
    }
    d->XSelectInput(d->dpy, w, X_EVENT_MASK);
    if (d->wm_delete && d->XSetWMProtocols) d->XSetWMProtocols(d->dpy, w, &d->wm_delete, 1);
    if (title && *title) d->XStoreName(d->dpy, w, title);
    XGC gc = d->XCreateGC(d->dpy, w, 0, NULL);
    d->XMapWindow(d->dpy, w);
    d->XFlush(d->dpy);
    *slot = (X11Win){.used = 1, .id = win_id, .win = w, .gc = gc, .width = width, .height = height};
    pthread_mutex_unlock(&d->lock);
    return 0;
}

static void x11_win_destroy(void *ctx, uint32_t win_id) {
    X11Display *d = ctx;
    pthread_mutex_lock(&d->lock);
    X11Win *w = find_by_id(d, win_id);
    if (w) {
        if (w->gc) d->XFreeGC(d->dpy, w->gc);
        if (w->win) d->XDestroyWindow(d->dpy, w->win);
        d->XFlush(d->dpy);
        memset(w, 0, sizeof(*w));
    }
    pthread_mutex_unlock(&d->lock);
}

static void x11_win_set_title(void *ctx, uint32_t win_id, const char *title) {
    X11Display *d = ctx;
    pthread_mutex_lock(&d->lock);
    X11Win *w = find_by_id(d, win_id);
    if (w && title) {
        d->XStoreName(d->dpy, w->win, title);
        d->XFlush(d->dpy);
    }
    pthread_mutex_unlock(&d->lock);
}

static void x11_win_set_content_size(void *ctx, uint32_t win_id, int32_t width, int32_t height) {
    X11Display *d = ctx;
    if (width <= 0 || height <= 0) return;
    pthread_mutex_lock(&d->lock);
    X11Win *w = find_by_id(d, win_id);
    if (w && (w->width != width || w->height != height)) {
        w->width = width;
        w->height = height;
        d->XResizeWindow(d->dpy, w->win, (unsigned int)width, (unsigned int)height);
        d->XFlush(d->dpy);
    }
    pthread_mutex_unlock(&d->lock);
}

static void x11_win_minimize(void *ctx, uint32_t win_id) {
    X11Display *d = ctx;
    if (!d || !d->XIconifyWindow) return;
    pthread_mutex_lock(&d->lock);
    X11Win *w = find_by_id(d, win_id);
    if (w) {
        d->XIconifyWindow(d->dpy, w->win, d->screen);
        d->XFlush(d->dpy);
    }
    pthread_mutex_unlock(&d->lock);
}

static void x11_win_present_argb(void *ctx, uint32_t win_id, const void *pixels,
                                 int32_t width, int32_t height, int32_t stride,
                                 int32_t scale, int has_alpha) {
    X11Display *d = ctx;
    (void)scale;
    (void)has_alpha;
    if (!pixels || width <= 0 || height <= 0 || stride < width * 4) return;
    pthread_mutex_lock(&d->lock);
    X11Win *w = find_by_id(d, win_id);
    if (w && w->gc) {
        size_t bytes = (size_t)stride * (size_t)height;
        char *copy = malloc(bytes);
        if (copy) {
            memcpy(copy, pixels, bytes);
            XImageMini *img = d->XCreateImage(d->dpy, d->visual, (unsigned int)d->depth, X_ZPIXMAP, 0,
                                              copy, (unsigned int)width, (unsigned int)height, 32, stride);
            if (img) {
                d->XPutImage(d->dpy, w->win, w->gc, img, 0, 0, 0, 0, (unsigned int)width, (unsigned int)height);
                d->XFlush(d->dpy);
                // The bytes are ours, from our malloc: libX11's XDestroyImage would free them with
                // the C library's free, which is not the allocator of this process's malloc.
                img->data = NULL;
                if (img->f.destroy_image) img->f.destroy_image(img);
            }
            free(copy);
        }
    }
    pthread_mutex_unlock(&d->lock);
}

static void x11_noop_policy(void *ctx, uint32_t win_id, HostWindowPolicy p) { (void)ctx; (void)win_id; (void)p; }
static void x11_noop_pos(void *ctx, uint32_t win_id, int32_t x, int32_t y) { (void)ctx; (void)win_id; (void)x; (void)y; }
static void x11_noop_u32(void *ctx, uint32_t win_id) { (void)ctx; (void)win_id; }
static void x11_noop_u32_u32(void *ctx, uint32_t win_id, uint32_t v) { (void)ctx; (void)win_id; (void)v; }
static void x11_noop_u32_int(void *ctx, uint32_t win_id, int v) { (void)ctx; (void)win_id; (void)v; }
static void x11_noop_ime(void *ctx, uint32_t win_id, int32_t x, int32_t y, int32_t w, int32_t h) {
    (void)ctx; (void)win_id; (void)x; (void)y; (void)w; (void)h;
}
static int32_t x11_get_scale(void *ctx) { (void)ctx; return 1; }
static void x11_get_screen_size(void *ctx, int32_t *w, int32_t *h) {
    X11Display *d = ctx;
    pthread_mutex_lock(&d->lock);
    *w = d->XDisplayWidth ? d->XDisplayWidth(d->dpy, d->screen) : 1280;
    *h = d->XDisplayHeight ? d->XDisplayHeight(d->dpy, d->screen) : 800;
    pthread_mutex_unlock(&d->lock);
}
static void x11_clip_set(void *ctx, const char *u, size_t n) { (void)ctx; (void)u; (void)n; }
static char *x11_clip_get(void *ctx, size_t *n) { (void)ctx; *n = 0; return NULL; }

static uint32_t x11_mods(unsigned int state) {
    uint32_t m = 0;
    if (state & 1u) m |= DISPLAY_MOD_SHIFT;
    if (state & 2u) m |= DISPLAY_MOD_LOCK;
    if (state & 4u) m |= DISPLAY_MOD_CTRL;
    if (state & 8u) m |= DISPLAY_MOD_ALT;
    if (state & 64u) m |= DISPLAY_MOD_META;
    return m;
}

void x11_display_poll(X11Display *d) {
    if (!d) return;
    for (;;) {
        XEventMini ev;
        uint32_t win_id = 0;
        pthread_mutex_lock(&d->lock);
        if (!d->XPending(d->dpy)) {
            pthread_mutex_unlock(&d->lock);
            return;
        }
        d->XNextEvent(d->dpy, &ev);
        X11Win *w = find_by_xwin(d, ev.xany.window);
        if (w) win_id = w->id;
        pthread_mutex_unlock(&d->lock);
        if (!win_id) continue;

        if (ev.type == X_MOTION_NOTIFY && d->cb.on_pointer_motion) {
            d->cb.on_pointer_motion(d->cb.ctx, win_id, (double)ev.xmotion.x, (double)ev.xmotion.y,
                                    (uint32_t)ev.xmotion.time);
        } else if ((ev.type == X_BUTTON_PRESS || ev.type == X_BUTTON_RELEASE) && d->cb.on_pointer_button) {
            uint32_t btn = ev.xbutton.button == 1 ? DISPLAY_BTN_LEFT
                         : ev.xbutton.button == 2 ? DISPLAY_BTN_MIDDLE
                         : ev.xbutton.button == 3 ? DISPLAY_BTN_RIGHT : 0;
            if (btn)
                d->cb.on_pointer_button(d->cb.ctx, win_id, btn, ev.type == X_BUTTON_PRESS ? 1u : 0u,
                                        (uint32_t)ev.xbutton.time);
        } else if ((ev.type == X_KEY_PRESS || ev.type == X_KEY_RELEASE) && d->cb.on_key) {
            uint32_t evdev = ev.xkey.keycode >= 8 ? ev.xkey.keycode - 8 : 0;
            uint32_t mods = x11_mods(ev.xkey.state);
            d->cb.on_key(d->cb.ctx, win_id, evdev, ev.type == X_KEY_PRESS ? 1u : 0u,
                         mods, 0, (mods & DISPLAY_MOD_LOCK), (uint32_t)ev.xkey.time);
        } else if (ev.type == X_FOCUS_IN && d->cb.on_focus) {
            d->cb.on_focus(d->cb.ctx, win_id, 1);
        } else if (ev.type == X_FOCUS_OUT && d->cb.on_focus) {
            d->cb.on_focus(d->cb.ctx, win_id, 0);
        } else if (ev.type == X_CONFIGURE_NOTIFY && d->cb.on_configure) {
            d->cb.on_configure(d->cb.ctx, win_id, ev.xconfigure.width, ev.xconfigure.height, 0, 0);
        } else if (ev.type == X_CLIENT_MESSAGE && (XAtom)ev.xclient.data.l[0] == d->wm_delete && d->cb.on_close) {
            d->cb.on_close(d->cb.ctx, win_id);
        }
    }
}

#define LOAD_SYM(field, name)                                     \
    do {                                                          \
        *(void **)&d->field = dlsym(d->lib, name);                \
        if (!d->field) {                                          \
            snprintf(why, why_size, "libX11 missing %s", name);   \
            x11_display_destroy(d);                               \
            return NULL;                                          \
        }                                                         \
    } while (0)

void x11_display_preload(void) {
    // Never closed: the reference keeps the library mapped for x11_display_create.
    if (!dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL)) (void)dlopen("libX11.so", RTLD_LAZY | RTLD_LOCAL);
}

X11Display *x11_display_create(char *why, size_t why_size) {
    X11Display *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    pthread_mutex_init(&d->lock, NULL);
    d->lib = dlopen("libX11.so.6", RTLD_LAZY | RTLD_LOCAL);
    if (!d->lib) d->lib = dlopen("libX11.so", RTLD_LAZY | RTLD_LOCAL);
    if (!d->lib) {
        snprintf(why, why_size, "cannot load libX11.so.6 (use --gui=headless without X11)");
        x11_display_destroy(d);
        return NULL;
    }
    LOAD_SYM(XOpenDisplay, "XOpenDisplay");
    LOAD_SYM(XCloseDisplay, "XCloseDisplay");
    LOAD_SYM(XDefaultScreen, "XDefaultScreen");
    LOAD_SYM(XRootWindow, "XRootWindow");
    LOAD_SYM(XDefaultVisual, "XDefaultVisual");
    LOAD_SYM(XDefaultDepth, "XDefaultDepth");
    LOAD_SYM(XDisplayWidth, "XDisplayWidth");
    LOAD_SYM(XDisplayHeight, "XDisplayHeight");
    LOAD_SYM(XCreateSimpleWindow, "XCreateSimpleWindow");
    LOAD_SYM(XDestroyWindow, "XDestroyWindow");
    LOAD_SYM(XMapWindow, "XMapWindow");
    LOAD_SYM(XSelectInput, "XSelectInput");
    LOAD_SYM(XStoreName, "XStoreName");
    LOAD_SYM(XResizeWindow, "XResizeWindow");
    LOAD_SYM(XCreateGC, "XCreateGC");
    LOAD_SYM(XFreeGC, "XFreeGC");
    LOAD_SYM(XCreateImage, "XCreateImage");
    LOAD_SYM(XPutImage, "XPutImage");
    LOAD_SYM(XFlush, "XFlush");
    LOAD_SYM(XPending, "XPending");
    LOAD_SYM(XNextEvent, "XNextEvent");
    LOAD_SYM(XInternAtom, "XInternAtom");
    LOAD_SYM(XSetWMProtocols, "XSetWMProtocols");
    *(void **)(&d->XIconifyWindow) = dlsym(d->lib, "XIconifyWindow");

    d->dpy = d->XOpenDisplay(NULL);
    if (!d->dpy) {
        snprintf(why, why_size, "cannot open X11 display (set DISPLAY or use --gui=headless)");
        x11_display_destroy(d);
        return NULL;
    }
    d->screen = d->XDefaultScreen(d->dpy);
    d->root = d->XRootWindow(d->dpy, d->screen);
    d->visual = d->XDefaultVisual(d->dpy, d->screen);
    d->depth = d->XDefaultDepth(d->dpy, d->screen);
    d->wm_delete = d->XInternAtom(d->dpy, "WM_DELETE_WINDOW", 0);
    return d;
}

void x11_display_set_callbacks(X11Display *d, const HostDisplayCallbacks *cb) {
    if (d && cb) d->cb = *cb;
}

HostDisplayHal x11_display_hal(X11Display *d) {
    return (HostDisplayHal){
        .ctx = d,
        .win_create = x11_win_create,
        .win_destroy = x11_win_destroy,
        .win_set_title = x11_win_set_title,
        .win_set_policy = x11_noop_policy,
        .win_set_content_size = x11_win_set_content_size,
        .win_set_position = x11_noop_pos,
        .win_begin_move = x11_noop_u32,
        .win_begin_resize = x11_noop_u32_u32,
        .win_minimize = x11_win_minimize,
        .win_set_maximized = x11_noop_u32_int,
        .win_set_fullscreen = x11_noop_u32_int,
        .win_set_ime_cursor_rect = x11_noop_ime,
        .win_present_argb = x11_win_present_argb,
        .get_scale = x11_get_scale,
        .get_screen_size = x11_get_screen_size,
        .clipboard_set_text = x11_clip_set,
        .clipboard_get_text = x11_clip_get,
    };
}

void x11_display_destroy(X11Display *d) {
    if (!d) return;
    if (d->dpy && d->XCloseDisplay) d->XCloseDisplay(d->dpy);
    if (d->lib) dlclose(d->lib);
    pthread_mutex_destroy(&d->lock);
    free(d);
}
