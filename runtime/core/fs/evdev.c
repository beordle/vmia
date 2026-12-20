// /dev/input/event0: the touchscreen over the instance's framebuffer (core/instance/screen.h), as
// Linux's input core and evdev give a multi-touch screen to user space. Its driver reports fingers
// with the slots of protocol B (input_mt_slot, input_mt_report_slot_state) and the single-touch
// pointer that input_mt_report_pointer_emulation derives (LINUX_BTN_TOUCH, LINUX_ABS_X, LINUX_ABS_Y); the input core
// passes on only what changed, and a frame (ended by LINUX_SYN_REPORT) only when something did. Every
// open file is a client of its own: it reads what was reported after it opened, from a cursor in
// the instance's ring of events, and gets LINUX_SYN_DROPPED when it fell a ring behind.

#include "core/instance/screen.h"
#include "core/instance/instance.h"
#include "core/linux_errno.h"
#include "core/fd/fd_events.h"
#include "core/task/clock.h"
#include "core/task/sys_cred.h"
#include "core/task/task.h"

#include <stdlib.h>
#include <string.h>

enum {
    LINUX_EV_SYN = 0x00, LINUX_EV_KEY = 0x01, LINUX_EV_ABS = 0x03, LINUX_EV_MAX = 0x1f,
    LINUX_SYN_REPORT = 0, LINUX_SYN_DROPPED = 3,
    LINUX_BTN_TOUCH = 0x14a, LINUX_KEY_MAX = 0x2ff,
    LINUX_ABS_X = 0x00, LINUX_ABS_Y = 0x01, LINUX_ABS_MT_SLOT = 0x2f,
    LINUX_ABS_MT_POSITION_X = 0x35, LINUX_ABS_MT_POSITION_Y = 0x36, LINUX_ABS_MT_TRACKING_ID = 0x39, LINUX_ABS_MAX = 0x3f,
    LINUX_REL_MAX = 0x0f, LINUX_MSC_MAX = 0x07, LINUX_SW_MAX = 0x10, LINUX_LED_MAX = 0x0f, LINUX_SND_MAX = 0x07,
    LINUX_FF_MAX = 0x7f,
    LINUX_INPUT_PROP_DIRECT = 0x01, LINUX_INPUT_PROP_MAX = 0x1f,
    LINUX_BUS_VIRTUAL = 0x06,
    LINUX_EV_VERSION = 0x010001,
    LINUX_TRKID_MAX = 0xffff,
    EVDEV_IOC_READ = 2u, EVDEV_IOC_WRITE = 1u,
};

#define EVDEV_IOC(dir, nr, size) (((uint32_t)(dir) << 30) | ((uint32_t)(size) << 16) | (0x45u << 8) | (uint32_t)(nr))

static const char device_name[] = "VMIA touchscreen";

static KernelScreen *lock_screen(Instance *instance) {
    if (!instance || !instance->screen) return NULL;
    KernelScreen *screen = instance->screen;
    kernel_ptable_lock_word(instance->processes, &screen->lock);
    if (!screen->width) {
        kernel_ptable_unlock_word(&screen->lock);
        return NULL;
    }
    return screen;
}

static void unlock_screen(KernelScreen *screen) { kernel_ptable_unlock_word(&screen->lock); }

static int is_mt_axis(uint16_t code) { return code == LINUX_ABS_MT_POSITION_X || code == LINUX_ABS_MT_POSITION_Y || code == LINUX_ABS_MT_TRACKING_ID; }

// The axes the touchscreen has, with their ranges (struct input_absinfo's minimum and maximum).
static int axis_range(const KernelScreen *screen, uint16_t code, int32_t *minimum, int32_t *maximum) {
    *minimum = 0;
    switch (code) {
    case LINUX_ABS_X: case LINUX_ABS_MT_POSITION_X: *maximum = (int32_t)screen->width - 1; return 1;
    case LINUX_ABS_Y: case LINUX_ABS_MT_POSITION_Y: *maximum = (int32_t)screen->height - 1; return 1;
    case LINUX_ABS_MT_SLOT: *maximum = KERNEL_TOUCH_SLOTS - 1; return 1;
    case LINUX_ABS_MT_TRACKING_ID: *maximum = LINUX_TRKID_MAX; return 1;
    }
    return 0;
}

static void queue(KernelScreen *screen, uint16_t type, uint16_t code, int32_t value, int64_t now) {
    screen->events[screen->head % KERNEL_TOUCH_EVENTS] =
        (KernelInputEvent){.time_ns = now, .grab = screen->grab, .type = type, .code = code, .value = value};
    ++screen->head;
}

// One event through the input core's filter (input_handle_event): it changes the device's state and
// is queued when it changed something. Returns 1 when queued.
static int handle_event(KernelScreen *screen, uint16_t type, uint16_t code, int32_t value, int64_t now) {
    int32_t minimum, maximum;
    switch (type) {
    case LINUX_EV_KEY:
        if (code != LINUX_BTN_TOUCH || (value != 0 && value != 1) || screen->touching == (uint8_t)value) return 0;
        screen->touching = (uint8_t)value;
        break;
    case LINUX_EV_ABS:
        if (!axis_range(screen, code, &minimum, &maximum)) return 0;
        if (code == LINUX_ABS_MT_SLOT) {
            // A slot out of range is ignored, as input_handle_abs_event ignores it.
            if (value < 0 || value >= KERNEL_TOUCH_SLOTS || value == screen->slot) return 0;
            screen->slot = value;
            break;
        }
        if (is_mt_axis(code)) {
            int32_t *at = code == LINUX_ABS_MT_TRACKING_ID ? &screen->tracking[screen->slot]
                          : code == LINUX_ABS_MT_POSITION_X ? &screen->slot_x[screen->slot]
                                                      : &screen->slot_y[screen->slot];
            if (*at == value) return 0;
            *at = value;
            break;
        }
        int32_t *at = code == LINUX_ABS_X ? &screen->abs_x : &screen->abs_y;
        if (*at == value) return 0;
        *at = value;
        break;
    default:
        return 0;
    }
    queue(screen, type, code, value, now);
    return 1;
}

static int32_t clamp(int32_t value, int32_t maximum) { return value < 0 ? 0 : value > maximum ? maximum : value; }

int kernel_touch_report(Instance *instance, const KernelTouchPoint *points, unsigned count) {
    if (count > KERNEL_TOUCH_SLOTS) count = KERNEL_TOUCH_SLOTS;
    int64_t now = kernel_clock_monotonic_ns();
    KernelScreen *screen = lock_screen(instance);
    if (!screen) return -LINUX_ENODEV;
    int changed = 0;
    for (unsigned slot = 0; slot < KERNEL_TOUCH_SLOTS; ++slot) {
        int down = slot < count && points[slot].down, was_down = screen->tracking[slot] >= 0;
        if (!down && !was_down) continue;
        int moved = 0;
        // input_mt_slot only for a slot that has something to say.
        if (down) {
            int32_t x = clamp(points[slot].x, (int32_t)screen->width - 1);
            int32_t y = clamp(points[slot].y, (int32_t)screen->height - 1);
            moved = !was_down || screen->slot_x[slot] != x || screen->slot_y[slot] != y;
            if (!moved) continue;
            changed |= handle_event(screen, LINUX_EV_ABS, LINUX_ABS_MT_SLOT, (int32_t)slot, now);
            if (!was_down) {
                int32_t id = screen->next_tracking;
                screen->next_tracking = (screen->next_tracking + 1) & LINUX_TRKID_MAX;
                changed |= handle_event(screen, LINUX_EV_ABS, LINUX_ABS_MT_TRACKING_ID, id, now);
            }
            changed |= handle_event(screen, LINUX_EV_ABS, LINUX_ABS_MT_POSITION_X, x, now);
            changed |= handle_event(screen, LINUX_EV_ABS, LINUX_ABS_MT_POSITION_Y, y, now);
        } else {
            changed |= handle_event(screen, LINUX_EV_ABS, LINUX_ABS_MT_SLOT, (int32_t)slot, now);
            changed |= handle_event(screen, LINUX_EV_ABS, LINUX_ABS_MT_TRACKING_ID, -1, now);
        }
    }
    // input_mt_report_pointer_emulation: LINUX_BTN_TOUCH while any finger is down, and the oldest
    // one's position (the earliest tracking id, modulo its range) as LINUX_ABS_X and LINUX_ABS_Y.
    int first = -1;
    for (unsigned slot = 0; slot < KERNEL_TOUCH_SLOTS; ++slot) {
        int32_t id = screen->tracking[slot];
        if (id < 0) continue;
        if (first < 0 || ((id - screen->tracking[first]) & ((LINUX_TRKID_MAX + 1) >> 1))) first = (int)slot;
    }
    changed |= handle_event(screen, LINUX_EV_KEY, LINUX_BTN_TOUCH, first >= 0, now);
    if (first >= 0) {
        changed |= handle_event(screen, LINUX_EV_ABS, LINUX_ABS_X, screen->slot_x[first], now);
        changed |= handle_event(screen, LINUX_EV_ABS, LINUX_ABS_Y, screen->slot_y[first], now);
    }
    if (changed) queue(screen, LINUX_EV_SYN, LINUX_SYN_REPORT, 0, now);
    unlock_screen(screen);
    if (changed && instance->wake) kernel_wake_notify(instance->wake, &screen->changed, GUEST_EVENT_IN);
    return 0;
}

// ---- The device file ----------------------------------------------------------------------------

typedef struct {
    Instance *instance;
    unsigned flags;
    uint64_t id;      // the client's, for EVIOCGRAB
    uint64_t cursor;  // the next event of the ring it reads
    int clock;        // EVIOCSCLOCKID: KERNEL_CLOCK_REALTIME, _MONOTONIC or _BOOTTIME
    int revoked;      // EVIOCREVOKE
    KernelWakeWatch watch;
} EvdevFile;

// Whether the client has an event to read: one of the ring not grabbed away from it, or the news
// that it fell behind. Moves its cursor past what it will never read. Under the screen's lock.
static int pending(EvdevFile *file, KernelScreen *screen, int *dropped) {
    *dropped = screen->head - file->cursor > KERNEL_TOUCH_EVENTS;
    if (*dropped) return 1;
    while (file->cursor != screen->head) {
        const KernelInputEvent *event = &screen->events[file->cursor % KERNEL_TOUCH_EVENTS];
        if (!event->grab || event->grab == file->id) return 1;
        ++file->cursor;
    }
    return 0;
}

// struct input_event: struct timeval (two longs: 4 bytes each in an IA-32 call), type, code, value.
static size_t event_size(void) { return kernel_current && kernel_current->compat_call ? 16 : 24; }

static void put_event(EvdevFile *file, unsigned char *out, size_t size, int64_t monotonic_ns, uint16_t type,
                      uint16_t code, int32_t value) {
    int64_t ns = monotonic_ns;
    if (file->clock == KERNEL_CLOCK_REALTIME) ns += kernel_clock_realtime_ns() - kernel_clock_monotonic_ns();
    else if (file->clock == KERNEL_CLOCK_BOOTTIME) ns += kernel_clock_boottime_ns() - kernel_clock_monotonic_ns();
    int64_t seconds = ns / 1000000000, microseconds = (ns % 1000000000) / 1000;
    if (size == 16) {
        int32_t s = (int32_t)seconds, us = (int32_t)microseconds;
        memcpy(out, &s, 4);
        memcpy(out + 4, &us, 4);
    } else {
        memcpy(out, &seconds, 8);
        memcpy(out + 8, &microseconds, 8);
    }
    memcpy(out + size - 8, &type, 2);
    memcpy(out + size - 6, &code, 2);
    memcpy(out + size - 4, &value, 4);
}

static int64_t evdev_read(void *object, void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    EvdevFile *file = object;
    size_t size = event_size();
    if (length && length < size) return -LINUX_EINVAL;
    if (file->revoked) return -LINUX_ENODEV;
    if (file->instance->wake) kernel_wake_arm(file->instance->wake, &file->instance->screen->changed);
    KernelScreen *screen = lock_screen(file->instance);
    if (!screen) return -LINUX_ENODEV;
    size_t done = 0;
    int dropped;
    while (done + size <= length && pending(file, screen, &dropped)) {
        if (dropped) {
            // evdev's __pass_event: the client's queue overflowed, the newest event stays after
            // LINUX_SYN_DROPPED.
            file->cursor = screen->head - 1;
            put_event(file, (unsigned char *)buffer + done, size, kernel_clock_monotonic_ns(), LINUX_EV_SYN, LINUX_SYN_DROPPED, 0);
        } else {
            const KernelInputEvent *event = &screen->events[file->cursor % KERNEL_TOUCH_EVENTS];
            put_event(file, (unsigned char *)buffer + done, size, event->time_ns, event->type, event->code,
                      event->value);
            ++file->cursor;
        }
        done += size;
    }
    unlock_screen(screen);
    return done ? (int64_t)done : length ? -LINUX_EAGAIN : 0;
}

// write(2) injects events, as evdev_write does for any writer: each one through the input core.
static int64_t evdev_write(void *object, const void *buffer, size_t length, unsigned open_flags) {
    (void)open_flags;
    EvdevFile *file = object;
    size_t size = event_size();
    if (length && length < size) return -LINUX_EINVAL;
    if (file->revoked) return -LINUX_ENODEV;
    if ((file->flags & KOPEN_ACCMODE) == KOPEN_RDONLY) return -LINUX_EBADF;
    int64_t now = kernel_clock_monotonic_ns();
    KernelScreen *screen = lock_screen(file->instance);
    if (!screen) return -LINUX_ENODEV;
    size_t done = 0;
    int queued = 0;
    for (; done + size <= length; done += size) {
        const unsigned char *at = (const unsigned char *)buffer + done;
        uint16_t type, code;
        int32_t value;
        memcpy(&type, at + size - 8, 2);
        memcpy(&code, at + size - 6, 2);
        memcpy(&value, at + size - 4, 4);
        if (type == LINUX_EV_SYN && code == LINUX_SYN_REPORT) {
            // input_handle_event passes a report on only after something to report.
            uint64_t last = screen->head ? screen->head - 1 : 0;
            if (screen->head && !(screen->events[last % KERNEL_TOUCH_EVENTS].type == LINUX_EV_SYN &&
                                  screen->events[last % KERNEL_TOUCH_EVENTS].code == LINUX_SYN_REPORT)) {
                queue(screen, LINUX_EV_SYN, LINUX_SYN_REPORT, 0, now);
                queued = 1;
            }
        } else {
            queued |= handle_event(screen, type, code, value, now);
        }
    }
    unlock_screen(screen);
    if (queued && file->instance->wake) kernel_wake_notify(file->instance->wake, &file->instance->screen->changed, GUEST_EVENT_IN);
    return (int64_t)done;
}

static uint32_t evdev_poll(void *object) {
    EvdevFile *file = object;
    if (file->revoked) return GUEST_EVENT_ERR | GUEST_EVENT_HUP;
    if (file->instance->wake) kernel_wake_arm(file->instance->wake, &file->instance->screen->changed);
    KernelScreen *screen = lock_screen(file->instance);
    if (!screen) return GUEST_EVENT_ERR | GUEST_EVENT_HUP;
    int dropped;
    uint32_t mask = GUEST_EVENT_OUT | GUEST_EVENT_WRNORM;
    if (pending(file, screen, &dropped)) mask |= GUEST_EVENT_IN | GUEST_EVENT_RDNORM;
    unlock_screen(screen);
    return mask;
}

static KernelWaiterQueue *evdev_wait_queue(void *object, int for_write) {
    EvdevFile *file = object;
    return for_write || !file->watch.point ? NULL : &file->watch.queue;
}

static void set_bit(unsigned char *bits, unsigned bit) { bits[bit / 8] |= (unsigned char)(1u << (bit % 8)); }

// bits_to_user: the bitmap of `max` + 1 bits, in longs of the caller's size, cut to `length`.
static int64_t put_bits(const GuestMemory *memory, uint64_t address, const unsigned char *bits, unsigned max,
                        size_t length) {
    size_t word = kernel_current && kernel_current->compat_call ? 4 : 8;
    size_t size = ((max + 1 + word * 8 - 1) / (word * 8)) * word;
    if (size > length) size = length;
    return guest_copy_out(memory, address, bits, size) ? -LINUX_EFAULT : (int64_t)size;
}

static int64_t put_string(const GuestMemory *memory, uint64_t address, const char *text, size_t length) {
    if (!text) return -LINUX_ENOENT;
    size_t size = strlen(text) + 1;
    if (size > length) size = length;
    return guest_copy_out(memory, address, text, size) ? -LINUX_EFAULT : (int64_t)size;
}

static int64_t evdev_ioctl(void *object, const GuestMemory *memory, uint32_t request, uint64_t argument) {
    EvdevFile *file = object;
    if (file->revoked) return -LINUX_ENODEV;
    uint32_t dir = request >> 30, size = (request >> 16) & 0x3fff, nr = request & 0xff;
    if (((request >> 8) & 0xff) != 0x45) return -LINUX_ENOTTY;
    KernelScreen *screen = lock_screen(file->instance);
    if (!screen) return -LINUX_ENODEV;
    // What the ioctls report, taken under the lock and copied out without it.
    unsigned char bits[96] = {0};
    unsigned max = 0;
    int64_t result = -LINUX_ENOTTY;
    int32_t value = 0, info[6] = {0};
    int32_t slots[1 + KERNEL_TOUCH_SLOTS] = {0};
    enum { NONE, BITS, INT, ABSINFO, SLOTS, NAME, NOSTRING } reply = NONE;
    if (dir == EVDEV_IOC_READ && nr == 0x01 && size == 4) {
        value = LINUX_EV_VERSION;
        reply = INT;
    } else if (dir == EVDEV_IOC_READ && nr == 0x02 && size == 8) {
        uint16_t id[4] = {LINUX_BUS_VIRTUAL, 0, 0, 0};
        memcpy(info, id, sizeof(id));
        reply = ABSINFO, size = 8;
    } else if (dir == EVDEV_IOC_READ && nr == 0x03 && size == 8) {
        result = -LINUX_ENOSYS; // EVIOCGREP: no autorepeat (EV_REP)
    } else if (dir == EVDEV_IOC_READ && nr == 0x06) {
        reply = NAME;
    } else if (dir == EVDEV_IOC_READ && (nr == 0x07 || nr == 0x08)) {
        reply = NOSTRING; // EVIOCGPHYS, EVIOCGUNIQ: the driver gives none
    } else if (dir == EVDEV_IOC_READ && nr == 0x09) {
        set_bit(bits, LINUX_INPUT_PROP_DIRECT);
        max = LINUX_INPUT_PROP_MAX, reply = BITS;
    } else if (dir == EVDEV_IOC_READ && nr == 0x0a) {
        // EVIOCGMTSLOTS: the code asked for, then each slot's value of it.
        if (size < 4) result = -LINUX_EINVAL;
        else reply = SLOTS;
    } else if (dir == EVDEV_IOC_READ && nr == 0x18) {
        if (screen->touching) set_bit(bits, LINUX_BTN_TOUCH);
        max = LINUX_KEY_MAX, reply = BITS;
    } else if (dir == EVDEV_IOC_READ && (nr == 0x19 || nr == 0x1a || nr == 0x1b)) {
        max = nr == 0x19 ? LINUX_LED_MAX : nr == 0x1a ? LINUX_SND_MAX : LINUX_SW_MAX, reply = BITS; // none on
    } else if (dir == EVDEV_IOC_READ && nr >= 0x20 && nr < 0x20 + LINUX_EV_MAX + 1) {
        switch (nr - 0x20) {
        case 0: set_bit(bits, LINUX_EV_SYN), set_bit(bits, LINUX_EV_KEY), set_bit(bits, LINUX_EV_ABS), max = LINUX_EV_MAX; break;
        case LINUX_EV_KEY: set_bit(bits, LINUX_BTN_TOUCH), max = LINUX_KEY_MAX; break;
        case LINUX_EV_ABS:
            set_bit(bits, LINUX_ABS_X), set_bit(bits, LINUX_ABS_Y), set_bit(bits, LINUX_ABS_MT_SLOT);
            set_bit(bits, LINUX_ABS_MT_POSITION_X), set_bit(bits, LINUX_ABS_MT_POSITION_Y), set_bit(bits, LINUX_ABS_MT_TRACKING_ID);
            max = LINUX_ABS_MAX;
            break;
        case 0x02: max = LINUX_REL_MAX; break;
        case 0x04: max = LINUX_MSC_MAX; break;
        case 0x05: max = LINUX_SW_MAX; break;
        case 0x11: max = LINUX_LED_MAX; break;
        case 0x12: max = LINUX_SND_MAX; break;
        case 0x15: max = LINUX_FF_MAX; break;
        default: max = 0; break;
        }
        reply = BITS;
        if (nr - 0x20 != 0 && nr - 0x20 != LINUX_EV_KEY && nr - 0x20 != LINUX_EV_ABS && !max) result = -LINUX_EINVAL;
        if (result == -LINUX_EINVAL) reply = NONE;
    } else if (dir == EVDEV_IOC_READ && nr >= 0x40 && nr <= 0x40 + LINUX_ABS_MAX && size >= 24) {
        uint16_t code = (uint16_t)(nr - 0x40);
        int32_t minimum, maximum;
        if (!axis_range(screen, code, &minimum, &maximum)) {
            result = -LINUX_EINVAL;
        } else {
            // The value of an MT axis but the slot is not the device's: it is each slot's.
            info[0] = code == LINUX_ABS_X ? screen->abs_x : code == LINUX_ABS_Y ? screen->abs_y
                      : code == LINUX_ABS_MT_SLOT ? screen->slot : 0;
            info[1] = minimum, info[2] = maximum;
            reply = ABSINFO, size = 24;
        }
    } else if (dir == EVDEV_IOC_WRITE && nr == 0x90 && size == 4) { // EVIOCGRAB
        if (argument) {
            result = screen->grab ? -LINUX_EBUSY : 0;
            if (!result) screen->grab = file->id;
        } else {
            result = screen->grab == file->id ? 0 : -LINUX_EINVAL;
            if (!result) screen->grab = 0;
        }
    } else if (dir == EVDEV_IOC_WRITE && nr == 0x91 && size == 4) { // EVIOCREVOKE
        result = argument ? -LINUX_EINVAL : 0;
        if (!result) {
            if (screen->grab == file->id) screen->grab = 0;
            file->revoked = 1;
        }
    } else if (dir == EVDEV_IOC_WRITE && nr == 0xa0 && size == 4) {
        reply = NONE;
        result = 1; // EVIOCSCLOCKID: read below, without the lock
    }
    if (reply == SLOTS) {
        uint32_t code;
        unlock_screen(screen);
        if (guest_copy_in(memory, argument, &code, 4)) return -LINUX_EFAULT;
        screen = lock_screen(file->instance);
        if (!screen) return -LINUX_ENODEV;
        if (code < LINUX_ABS_MT_POSITION_X || !is_mt_axis((uint16_t)code)) {
            unlock_screen(screen);
            return -LINUX_EINVAL;
        }
        slots[0] = (int32_t)code;
        for (unsigned slot = 0; slot < KERNEL_TOUCH_SLOTS; ++slot)
            slots[1 + slot] = code == LINUX_ABS_MT_TRACKING_ID ? screen->tracking[slot]
                              : code == LINUX_ABS_MT_POSITION_X ? screen->slot_x[slot] : screen->slot_y[slot];
    }
    unlock_screen(screen);
    switch (reply) {
    case BITS: return put_bits(memory, argument, bits, max, size);
    case INT: return guest_copy_out(memory, argument, &value, 4) ? -LINUX_EFAULT : 0;
    case ABSINFO: return guest_copy_out(memory, argument, info, size) ? -LINUX_EFAULT : 0;
    case NAME: return put_string(memory, argument, device_name, size);
    case NOSTRING: return -LINUX_ENOENT;
    case SLOTS: {
        size_t bytes = sizeof(slots) < size ? sizeof(slots) : size;
        return guest_copy_out(memory, argument, slots, bytes) ? -LINUX_EFAULT : 0;
    }
    case NONE: break;
    }
    if (dir == EVDEV_IOC_WRITE && nr == 0xa0 && size == 4) {
        int32_t clock;
        if (guest_copy_in(memory, argument, &clock, 4)) return -LINUX_EFAULT;
        if (clock != KERNEL_CLOCK_REALTIME && clock != KERNEL_CLOCK_MONOTONIC && clock != KERNEL_CLOCK_BOOTTIME)
            return -LINUX_EINVAL;
        file->clock = clock;
        return 0;
    }
    return result;
}

void kernel_evdev_stat(KernelStat *out) {
    *out = (KernelStat){.ino = 522, .mode = 0020666u, .nlink = 1, .rdev_major = KERNEL_INPUT_MAJOR,
                        .rdev_minor = KERNEL_EVDEV_MINOR_BASE,
                        .rdev = ((uint64_t)KERNEL_INPUT_MAJOR << 8) | KERNEL_EVDEV_MINOR_BASE, .blksize = 4096};
}

static int evdev_stat(void *object, KernelStat *out) {
    (void)object;
    kernel_evdev_stat(out);
    return 0;
}

static int evdev_get_flags(void *object) { return (int)((EvdevFile *)object)->flags; }

static int evdev_set_flags(void *object, unsigned flags) {
    EvdevFile *file = object;
    file->flags = (file->flags & KOPEN_ACCMODE) | (flags & (KOPEN_NONBLOCK | KOPEN_APPEND));
    return 0;
}

static int evdev_describe(void *object, char *out, size_t capacity) {
    (void)object;
    static const char path[] = "/dev/input/event0";
    if (capacity < sizeof(path)) return -LINUX_ENAMETOOLONG;
    memcpy(out, path, sizeof(path));
    return 0;
}

// A thread of the parent that waited on the device as it forked is not in the child.
static int evdev_after_fork(void *object, int in_child) {
    EvdevFile *file = object;
    if (in_child && file->watch.point) kernel_wq_forked(&file->watch.queue);
    return 0;
}

static void evdev_close(void *object) {
    EvdevFile *file = object;
    KernelScreen *screen = lock_screen(file->instance);
    if (screen) {
        if (screen->grab == file->id) screen->grab = 0;
        unlock_screen(screen);
    }
    if (file->watch.point) kernel_wake_unwatch(file->instance->wake, &file->watch);
    free(file);
}

static const KernelFileOps evdev_ops = {
    .scope = KSCOPE_PROCESS,
    .after_fork = evdev_after_fork,
    .read = evdev_read,
    .write = evdev_write,
    .ioctl_guest = evdev_ioctl,
    .poll_mask = evdev_poll,
    .wait_queue = evdev_wait_queue,
    .get_flags = evdev_get_flags,
    .set_flags = evdev_set_flags,
    .stat = evdev_stat,
    .describe = evdev_describe,
    .close = evdev_close,
};

int kernel_evdev_open(Instance *instance, unsigned flags, GuestFdResource *out) {
    KernelScreen *screen = lock_screen(instance);
    if (!screen) return -LINUX_ENODEV;
    EvdevFile *file = calloc(1, sizeof(*file));
    if (!file) {
        unlock_screen(screen);
        return -LINUX_ENOMEM;
    }
    file->instance = instance;
    file->flags = flags & (KOPEN_ACCMODE | KOPEN_NONBLOCK | KOPEN_APPEND);
    file->id = ++screen->next_client;
    file->cursor = screen->head; // a new client reads what comes after it opened
    file->clock = KERNEL_CLOCK_REALTIME;
    unlock_screen(screen);
    if (instance->wake) kernel_wake_watch(instance->wake, &file->watch, &instance->screen->changed);
    *out = (GuestFdResource){.metadata = file, .kind = GUEST_FILE_KERNEL, .ops = &evdev_ops};
    return 0;
}
