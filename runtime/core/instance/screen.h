#ifndef VMIA_CORE_INSTANCE_SCREEN_H
#define VMIA_CORE_INSTANCE_SCREEN_H

// The instance's screen (refactor/43-android-devices.md, "屏幕与触摸屏"): a Linux framebuffer,
// /dev/fb0 (fbdev, major 29), and the touchscreen over it, /dev/input/event0 (evdev, major 13, a
// multi-touch device of protocol B with INPUT_PROP_DIRECT). What a guest that drives a display
// itself reads and writes, as a phone's or a kiosk's kernel gives it: Android's gralloc and
// HWC2OnFbAdapter post to the framebuffer, its InputReader reads the touchscreen.
//
// Linux's semantics are here, once; a host's display (display/screen.c) shows the framebuffer's
// pixels in a window and reports the pointer or the fingers over that window as touches. The state
// is in the instance's shared memory, as every process of the instance opens the devices; the
// pixels are an unnamed file of the instance's tmpfs ("/dev/shm" store, core/fs/tmpfs.h), which
// every process maps as it maps a memfd. The instance has a screen only when its command line asks
// for one (--gui=screen=WxH, core/instance/run_spec.h); otherwise neither device is there.

#include "core/event/wake.h"
#include "core/fd/fd_table.h"
#include "core/guest.h"

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>

struct Instance;

enum {
    KERNEL_FB_MAJOR = 29,
    KERNEL_INPUT_MAJOR = 13,
    KERNEL_EVDEV_MINOR_BASE = 64,          // event0 is 13:64
    KERNEL_SCREEN_MAX_SIDE = 8192,
    KERNEL_TOUCH_SLOTS = 10,               // ABS_MT_SLOT's range: 0 .. 9
    KERNEL_TOUCH_EVENTS = 1024,            // the events a client may be behind before SYN_DROPPED
};

// One input event as the device keeps it: the guest's CLOCK_MONOTONIC time it was reported at, and
// the client that grabbed the device then (0: every client reads it).
typedef struct {
    int64_t time_ns;
    uint64_t grab;
    uint16_t type, code;
    int32_t value;
} KernelInputEvent;

typedef struct {
    _Atomic uint32_t lock; // kernel_ptable_lock_word: everything below
    // The framebuffer: 0 width while the instance has none. Its pixels are 32 bits, R, G, B, X in
    // memory (red at bit 0 of a little-endian word, as fbdev's red.offset says).
    uint32_t width, height, line_length;
    uint32_t mount;     // the tmpfs store mount of its pixels (kernel_tmpfs_segment_create)
    uint64_t ino, identity;
    _Atomic uint32_t fb_opened; // non-zero once any guest process opens /dev/fb0

    // The touchscreen: its axes' current values, the slots' (ABS_MT_*) and the keys'.
    int32_t slot;                         // ABS_MT_SLOT's value
    int32_t tracking[KERNEL_TOUCH_SLOTS]; // ABS_MT_TRACKING_ID per slot: -1 is no finger
    int32_t slot_x[KERNEL_TOUCH_SLOTS], slot_y[KERNEL_TOUCH_SLOTS];
    int32_t abs_x, abs_y;                 // ABS_X and ABS_Y: the first finger's
    uint8_t touching;                     // BTN_TOUCH
    int32_t next_tracking;                // the next tracking id handed out (0 .. 65535)
    uint64_t grab;                        // the client that has it grabbed (EVIOCGRAB), or 0
    uint64_t next_client;                 // client ids, from 1
    uint64_t head;                        // events reported so far
    KernelInputEvent events[KERNEL_TOUCH_EVENTS];
    KernelWakePoint changed;              // readers of the touchscreen wait on it
} KernelScreen;

// The instance gets a screen of `width` x `height` pixels: its framebuffer's pixels are made, black,
// and the two devices appear. Once, before the guest runs; -EEXIST for a second one.
int kernel_screen_create(struct Instance *instance, uint32_t width, uint32_t height);
// Whether the instance has a screen, and its size.
bool kernel_screen_present(struct Instance *instance, uint32_t *width, uint32_t *height);
bool kernel_screen_fb_opened(struct Instance *instance);
// The host memory object of the framebuffer's pixels in this process (core/host_memory.h), for a
// display to read them through a view: *handle, the size of a view (*size), the bytes of a row
// (*line_length). Like a firmware framebuffer's, nothing says when the guest wrote them: a display
// scans them out as often as it refreshes.
int kernel_screen_pixels(struct Instance *instance, int64_t *handle, uint64_t *size, uint32_t *line_length);

// The host reports the fingers on the screen: points[i] is the finger in slot i, for the first
// `count` slots (at most KERNEL_TOUCH_SLOTS); a slot whose point is not `down`, or past `count`, has
// no finger, and a finger it had is lifted. A finger down at (x, y), in the framebuffer's pixels,
// clamped to it, keeps its slot and tracking id while it stays down, whatever the other fingers do:
// the host keeps a finger in the slot it went down in, as a touchscreen's driver keeps a contact in
// its slot (input_mt_assign_slots). One report is one frame of events, ended by SYN_REPORT, of only
// what changed, as Linux's input core passes them on. 0, or -ENODEV without a screen.
typedef struct {
    int32_t x, y;
    bool down;
} KernelTouchPoint;
int kernel_touch_report(struct Instance *instance, const KernelTouchPoint *points, unsigned count);

// /dev/fb0 and /dev/input/event0 (core/fs/devfs.c).
int kernel_fb_open(struct Instance *instance, unsigned flags, GuestFdResource *out);
void kernel_fb_stat(KernelStat *out);
int kernel_evdev_open(struct Instance *instance, unsigned flags, GuestFdResource *out);
void kernel_evdev_stat(KernelStat *out);

#endif
