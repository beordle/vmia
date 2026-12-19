// The instance's screen (runtime/core/instance/screen.h): the framebuffer /dev/fb0 and the
// touchscreen /dev/input/event0, as Linux's fbdev (a firmware framebuffer's driver: efifb,
// simplefb) and evdev (a multi-touch screen of protocol B) give them.
//
//   screen W H X Y             the screen is W x H; a click comes at X, Y once the frame shows
//                              something (vmia run --gui=headless,screen=WxH,wayland=off
//                              --debug gui-tap=X,Y)
//   fingers W H X1 Y1 X2 Y2    two fingers instead (the browser page's touch, tests/web/page.mjs):
//                              one down at X1, Y1, a second at X2, Y2 while it stays, then the
//                              first lifted while the second stays, then the second
//
// It paints the left half red and the right half blue, and waits up to 30 seconds for the touch.
// Exits 0 and prints "screen ok" (or "fingers ok"); 77 where the machine has no /dev/fb0 (a
// container, most hosts: natively it needs a framebuffer and a touchscreen to compare with).

#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <linux/input.h>
#include <poll.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

static int failures;

#define CHECK(condition, ...)                                                                                  \
    do {                                                                                                       \
        if (!(condition)) {                                                                                    \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                                                        \
            printf(__VA_ARGS__);                                                                               \
            printf("\n");                                                                                      \
            ++failures;                                                                                        \
        }                                                                                                      \
    } while (0)

static int has_bit(const unsigned char *bits, unsigned bit) { return (bits[bit / 8] >> (bit % 8)) & 1; }

static long long monotonic_us(void) {
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (long long)now.tv_sec * 1000000 + now.tv_nsec / 1000;
}

static void check_framebuffer(int fb, unsigned width, unsigned height, size_t *smem) {
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    CHECK(ioctl(fb, FBIOGET_VSCREENINFO, &var) == 0, "FBIOGET_VSCREENINFO: %s", strerror(errno));
    CHECK(var.xres == width && var.yres == height, "mode %ux%u", var.xres, var.yres);
    CHECK(var.xres_virtual == width && var.yres_virtual == height, "virtual %ux%u", var.xres_virtual, var.yres_virtual);
    CHECK(var.bits_per_pixel == 32, "bpp %u", var.bits_per_pixel);
    CHECK(var.red.offset == 0 && var.red.length == 8 && var.green.offset == 8 && var.blue.offset == 16,
          "rgb %u/%u %u %u", var.red.offset, var.red.length, var.green.offset, var.blue.offset);
    CHECK(ioctl(fb, FBIOGET_FSCREENINFO, &fix) == 0, "FBIOGET_FSCREENINFO: %s", strerror(errno));
    CHECK(fix.line_length == width * 4, "line_length %u", fix.line_length);
    CHECK(fix.smem_len >= fix.line_length * height, "smem_len %u", fix.smem_len);
    CHECK(fix.visual == FB_VISUAL_TRUECOLOR && fix.type == FB_TYPE_PACKED_PIXELS, "visual %u type %u", fix.visual,
          fix.type);
    *smem = fix.smem_len;
    // Gralloc asks for two screens to flip between; a driver without fb_check_var keeps its mode
    // and says so by giving it back.
    struct fb_var_screeninfo asked = var;
    asked.yres_virtual = height * 2;
    CHECK(ioctl(fb, FBIOPUT_VSCREENINFO, &asked) == 0, "FBIOPUT_VSCREENINFO: %s", strerror(errno));
    CHECK(asked.yres_virtual == height, "kept yres_virtual %u", asked.yres_virtual);
    asked = var;
    CHECK(ioctl(fb, FBIOPAN_DISPLAY, &asked) == -1 && errno == EINVAL, "FBIOPAN_DISPLAY: %s", strerror(errno));
    CHECK(mmap(NULL, fix.smem_len + 4096, PROT_READ, MAP_SHARED, fb, 0) == MAP_FAILED && errno == EINVAL,
          "a mapping past smem_len");
}

static void paint(int fb, unsigned width, unsigned height, size_t smem) {
    unsigned *pixels = mmap(NULL, smem, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    CHECK(pixels != MAP_FAILED, "mmap: %s", strerror(errno));
    if (pixels == MAP_FAILED) return;
    for (unsigned y = 0; y < height; ++y)
        for (unsigned x = 0; x < width; ++x) pixels[y * width + x] = x < width / 2 ? 0x000000ffu : 0x00ff0000u; // R, G, B, X
    unsigned seen = 0;
    CHECK(pread(fb, &seen, 4, (off_t)(width - 1) * 4) == 4 && seen == 0x00ff0000u, "read back %08x", seen);
    munmap(pixels, smem);
}

static void check_touchscreen(int input) {
    int version = 0;
    struct input_id id;
    char name[64] = {0};
    unsigned char bits[KEY_MAX / 8 + 1];
    CHECK(ioctl(input, EVIOCGVERSION, &version) == 0 && version == EV_VERSION, "version %x", version);
    CHECK(ioctl(input, EVIOCGID, &id) == 0 && id.bustype == BUS_VIRTUAL, "bus %u", id.bustype);
    CHECK(ioctl(input, EVIOCGNAME(sizeof(name)), name) == (int)strlen(name) + 1, "name '%s'", name);
    memset(bits, 0, sizeof(bits));
    CHECK(ioctl(input, EVIOCGPROP(sizeof(bits)), bits) > 0 && has_bit(bits, INPUT_PROP_DIRECT), "INPUT_PROP_DIRECT");
    memset(bits, 0, sizeof(bits));
    CHECK(ioctl(input, EVIOCGBIT(0, sizeof(bits)), bits) == sizeof(long) && has_bit(bits, EV_SYN) &&
              has_bit(bits, EV_KEY) && has_bit(bits, EV_ABS) && !has_bit(bits, EV_REL),
          "event types");
    memset(bits, 0, sizeof(bits));
    CHECK(ioctl(input, EVIOCGBIT(EV_KEY, sizeof(bits)), bits) == (KEY_MAX + 1) / 8 && has_bit(bits, BTN_TOUCH),
          "BTN_TOUCH");
    memset(bits, 0, sizeof(bits));
    CHECK(ioctl(input, EVIOCGBIT(EV_ABS, sizeof(bits)), bits) == 8 && has_bit(bits, ABS_X) && has_bit(bits, ABS_Y) &&
              has_bit(bits, ABS_MT_SLOT) && has_bit(bits, ABS_MT_POSITION_X) && has_bit(bits, ABS_MT_POSITION_Y) &&
              has_bit(bits, ABS_MT_TRACKING_ID) && !has_bit(bits, ABS_PRESSURE),
          "axes");
    struct input_absinfo info;
    CHECK(ioctl(input, EVIOCGABS(ABS_MT_SLOT), &info) == 0 && info.minimum == 0 && info.maximum >= 1, "slots");
    CHECK(ioctl(input, EVIOCGABS(ABS_MT_TRACKING_ID), &info) == 0 && info.maximum == 65535, "tracking ids");
    CHECK(ioctl(input, EVIOCGABS(ABS_PRESSURE), &info) == -1 && errno == EINVAL, "no pressure");
    int clock = CLOCK_MONOTONIC;
    CHECK(ioctl(input, EVIOCSCLOCKID, &clock) == 0, "EVIOCSCLOCKID: %s", strerror(errno));
    struct input_event event;
    CHECK(read(input, &event, sizeof(event)) == -1 && errno == EAGAIN, "nothing to read yet");
    CHECK(read(input, &event, sizeof(event) - 1) == -1 && errno == EINVAL, "a short read");
}

// The click at (x, y): a finger down, then up, each a frame of its own.
static void check_tap(int input, int x, int y) {
    struct pollfd ready = {.fd = input, .events = POLLIN};
    CHECK(poll(&ready, 1, 30000) == 1 && (ready.revents & POLLIN), "no touch in 30 s");
    int down = 0, up = 0, frames = 0, tracking = -2, at_x = -1, at_y = -1, abs_x = -1, abs_y = -1;
    long long now = monotonic_us();
    while (!up && frames < 8) {
        struct input_event events[16];
        ssize_t got = read(input, events, sizeof(events));
        if (got < 0 && errno == EAGAIN) {
            poll(&ready, 1, 5000);
            continue;
        }
        CHECK(got > 0 && got % sizeof(struct input_event) == 0, "read %zd", got);
        if (got <= 0) break;
        for (size_t i = 0; i < (size_t)got / sizeof(struct input_event); ++i) {
            const struct input_event *e = &events[i];
            long long when = (long long)e->input_event_sec * 1000000 + e->input_event_usec;
            CHECK(when <= monotonic_us() && when > now - 60000000, "timestamp on CLOCK_MONOTONIC");
            if (e->type == EV_ABS && e->code == ABS_MT_TRACKING_ID) tracking = e->value;
            if (e->type == EV_ABS && e->code == ABS_MT_POSITION_X) at_x = e->value;
            if (e->type == EV_ABS && e->code == ABS_MT_POSITION_Y) at_y = e->value;
            if (e->type == EV_ABS && e->code == ABS_X) abs_x = e->value;
            if (e->type == EV_ABS && e->code == ABS_Y) abs_y = e->value;
            if (e->type == EV_KEY && e->code == BTN_TOUCH) e->value ? ++down : ++up;
            if (e->type == EV_SYN && e->code == SYN_REPORT) {
                ++frames;
                if (frames == 1) {
                    CHECK(down == 1 && tracking >= 0, "a finger down in the first frame");
                    CHECK(at_x == x && at_y == y && abs_x == x && abs_y == y, "at %d,%d (%d,%d)", at_x, at_y, abs_x,
                          abs_y);
                }
            }
        }
    }
    CHECK(down == 1 && up == 1 && frames == 2 && tracking == -1, "down %d up %d frames %d tracking %d", down, up,
          frames, tracking);
    unsigned char keys[KEY_MAX / 8 + 1] = {0};
    CHECK(ioctl(input, EVIOCGKEY(sizeof(keys)), keys) > 0 && !has_bit(keys, BTN_TOUCH), "BTN_TOUCH is up");
}

// Two fingers, as a multi-touch screen of protocol B reports them: each in a slot of its own with a
// tracking id of its own, a finger keeping its slot and its id while the other comes and goes, and
// the pointer emulation (BTN_TOUCH, ABS_X and ABS_Y) following the oldest finger. The states the
// frames go through, ignoring frames that only move a finger: none, A, A and B, B, none.
static void check_fingers(int input, int x1, int y1, int x2, int y2) {
    enum { SLOTS = 16 };
    struct pollfd ready = {.fd = input, .events = POLLIN};
    CHECK(poll(&ready, 1, 30000) == 1 && (ready.revents & POLLIN), "no touch in 30 s");
    int slot = 0, tracking[SLOTS], at_x[SLOTS] = {0}, at_y[SLOTS] = {0}, abs_x = -1, abs_y = -1, touch = 0;
    for (int i = 0; i < SLOTS; ++i) tracking[i] = -1;
    int state = 0, a = -1, b = -1, id_a = -1, id_b = -1;
    for (long long until = monotonic_us() + 30000000; state < 4 && monotonic_us() < until;) {
        struct input_event events[32];
        ssize_t got = read(input, events, sizeof(events));
        if (got < 0 && errno == EAGAIN) {
            poll(&ready, 1, 1000);
            continue;
        }
        CHECK(got > 0 && got % sizeof(struct input_event) == 0, "read %zd", got);
        if (got <= 0) break;
        for (size_t i = 0; i < (size_t)got / sizeof(struct input_event); ++i) {
            const struct input_event *e = &events[i];
            if (e->type == EV_ABS && e->code == ABS_MT_SLOT) slot = e->value;
            CHECK(slot >= 0 && slot < SLOTS, "slot %d", slot);
            if (slot < 0 || slot >= SLOTS) return;
            if (e->type == EV_ABS && e->code == ABS_MT_TRACKING_ID) tracking[slot] = e->value;
            if (e->type == EV_ABS && e->code == ABS_MT_POSITION_X) at_x[slot] = e->value;
            if (e->type == EV_ABS && e->code == ABS_MT_POSITION_Y) at_y[slot] = e->value;
            if (e->type == EV_ABS && e->code == ABS_X) abs_x = e->value;
            if (e->type == EV_ABS && e->code == ABS_Y) abs_y = e->value;
            if (e->type == EV_KEY && e->code == BTN_TOUCH) touch = e->value;
            if (e->type != EV_SYN || e->code != SYN_REPORT) continue;
            int down = 0, first = -1;
            for (int k = 0; k < SLOTS; ++k)
                if (tracking[k] >= 0) ++down, first = first < 0 ? k : first;
            if (state == 0 && down == 1) { // A
                a = first, id_a = tracking[a], state = 1;
                CHECK(at_x[a] == x1 && at_y[a] == y1, "A at %d,%d", at_x[a], at_y[a]);
                CHECK(touch && abs_x == x1 && abs_y == y1, "BTN_TOUCH %d at %d,%d with A", touch, abs_x, abs_y);
            } else if (state == 1 && down == 2) { // A and B
                for (int k = 0; k < SLOTS; ++k)
                    if (tracking[k] >= 0 && k != a) b = k;
                id_b = tracking[b], state = 2;
                CHECK(tracking[a] == id_a && id_b != id_a, "A keeps its id %d (%d), B has its own %d", id_a,
                      tracking[a], id_b);
                CHECK(at_x[b] == x2 && at_y[b] == y2, "B at %d,%d", at_x[b], at_y[b]);
                CHECK(abs_x == x1 && abs_y == y1, "the pointer stays with A, at %d,%d", abs_x, abs_y);
            } else if (state == 2 && down == 1) { // B
                state = 3;
                CHECK(tracking[a] == -1 && tracking[b] == id_b, "B stays in slot %d with id %d (%d), A lifted (%d)", b,
                      id_b, tracking[b], tracking[a]);
                CHECK(touch && abs_x == x2 && abs_y == y2, "the pointer goes to B, at %d,%d", abs_x, abs_y);
            } else if (state == 3 && down == 0) {
                state = 4;
                CHECK(!touch, "BTN_TOUCH up");
            } else if (down != (state == 1 ? 1 : state == 2 ? 2 : state == 3 ? 1 : 0)) {
                CHECK(0, "from state %d to %d fingers", state, down);
                return;
            }
        }
    }
    CHECK(state == 4, "the fingers stopped in state %d", state);
}

// A writer's events reach the other clients through the input core, and a grab keeps them to one.
static void check_clients(int input) {
    int writer = open("/dev/input/event0", O_RDWR | O_NONBLOCK);
    CHECK(writer >= 0, "a second client: %s", strerror(errno));
    if (writer < 0) return;
    CHECK(ioctl(writer, EVIOCGRAB, 1) == 0, "grab");
    CHECK(ioctl(input, EVIOCGRAB, 1) == -1 && errno == EBUSY, "a second grab");
    struct input_event sent[2] = {{.type = EV_KEY, .code = BTN_TOUCH, .value = 1}, {.type = EV_SYN, .code = SYN_REPORT}};
    CHECK(write(writer, sent, sizeof(sent)) == sizeof(sent), "write: %s", strerror(errno));
    struct input_event got[4];
    CHECK(read(input, got, sizeof(got)) == -1 && errno == EAGAIN, "grabbed away");
    CHECK(read(writer, got, sizeof(got)) == 2 * sizeof(struct input_event) && got[0].code == BTN_TOUCH &&
              got[0].value == 1 && got[1].type == EV_SYN,
          "the grabber reads them");
    CHECK(ioctl(writer, EVIOCGRAB, 0) == 0, "ungrab");
    sent[0].value = 0;
    CHECK(write(writer, sent, sizeof(sent)) == sizeof(sent), "write");
    CHECK(read(input, got, sizeof(got)) == 2 * sizeof(struct input_event) && got[0].value == 0, "after the grab");
    // The same value again changes nothing: the input core passes no event, and no empty frame.
    CHECK(write(writer, sent, sizeof(sent)) == sizeof(sent), "write");
    CHECK(read(input, got, sizeof(got)) == -1 && errno == EAGAIN, "a repeated value");
    close(writer);
}

int main(int argc, char **argv) {
    int fingers = argc == 8 && !strcmp(argv[1], "fingers");
    if (!fingers && (argc != 6 || strcmp(argv[1], "screen"))) {
        fprintf(stderr, "usage: screen screen W H X Y | fingers W H X1 Y1 X2 Y2\n");
        return 2;
    }
    unsigned width = (unsigned)atoi(argv[2]), height = (unsigned)atoi(argv[3]);
    int x = atoi(argv[4]), y = atoi(argv[5]);
    int fb = open("/dev/fb0", O_RDWR | O_CLOEXEC);
    if (fb < 0 && errno == ENOENT) {
        printf("skip: no /dev/fb0\n");
        return 77;
    }
    CHECK(fb >= 0, "open /dev/fb0: %s", strerror(errno));
    int input = open("/dev/input/event0", O_RDONLY | O_NONBLOCK | O_CLOEXEC);
    CHECK(input >= 0, "open /dev/input/event0: %s", strerror(errno));
    if (fb < 0 || input < 0) return 1;
    size_t smem = 0;
    check_framebuffer(fb, width, height, &smem);
    check_touchscreen(input);
    paint(fb, width, height, smem); // the display shows it, and the click comes
    if (fingers) check_fingers(input, x, y, atoi(argv[6]), atoi(argv[7]));
    else check_tap(input, x, y);
    check_clients(input);
    if (failures) return 1;
    printf(fingers ? "fingers ok\n" : "screen ok\n");
    return 0;
}
