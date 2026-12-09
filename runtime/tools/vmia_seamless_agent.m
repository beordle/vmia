// VMIA Darwin Guest Seamless Agent (Phase 1: Pointer + Scroll + Keyboard + Bidirectional Clipboard)
// Bridges VMIA's cross-platform standardized IOKit HID & Clipboard channels into macOS WindowServer/AppKit.
#import <ApplicationServices/ApplicationServices.h>
#import <AppKit/AppKit.h>
#import <IOKit/IOKitLib.h>
#import <mach/mach.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

static io_connect_t open_hid(const char *name) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching(name));
    if (!svc) return 0;
    io_connect_t conn = 0;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0x00484944u, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || !conn) return 0;
    uint64_t opt = 0;
    if (IOConnectCallScalarMethod(conn, 1, &opt, 1, NULL, NULL) != KERN_SUCCESS) {
        IOServiceClose(conn);
        return 0;
    }
    return conn;
}

static int hid_get_report(io_connect_t conn, uint8_t *buf, size_t *len) {
    uint64_t in[3] = {0, 0, 0};
    return IOConnectCallMethod(conn, 12, in, 3, NULL, 0, NULL, NULL, buf, len) == KERN_SUCCESS ? 0 : -1;
}

static int hid_clipboard_get(io_connect_t conn, uint64_t prev_serial, uint64_t *out_serial,
                             uint64_t *out_origin, char *buf, size_t *len) {
    uint64_t out_sc[2] = {0, 0};
    uint32_t out_cnt = 2;
    kern_return_t kr = IOConnectCallMethod(conn, 13, &prev_serial, 1, NULL, 0, out_sc, &out_cnt, buf, len);
    if (kr != KERN_SUCCESS) return -1;
    *out_serial = out_sc[0];
    *out_origin = out_sc[1];
    return 0;
}

static int hid_clipboard_set(io_connect_t conn, const char *buf, size_t len, uint64_t *out_serial) {
    if (len > 4096) len = 4096;
    uint64_t out_sc = 0;
    uint32_t out_cnt = 1;
    kern_return_t kr = IOConnectCallMethod(conn, 14, NULL, 0, buf, len, &out_sc, &out_cnt, NULL, NULL);
    if (kr != KERN_SUCCESS) return -1;
    if (out_serial) *out_serial = out_sc;
    return 0;
}

static int hid_to_vk(uint8_t h) {
    static const int16_t map[256] = {
        [0x04] = 0x00, [0x05] = 0x0b, [0x06] = 0x08, [0x07] = 0x02,
        [0x08] = 0x0e, [0x09] = 0x03, [0x0a] = 0x05, [0x0b] = 0x04,
        [0x0c] = 0x22, [0x0d] = 0x26, [0x0e] = 0x28, [0x0f] = 0x25,
        [0x10] = 0x2e, [0x11] = 0x2d, [0x12] = 0x1f, [0x13] = 0x23,
        [0x14] = 0x0c, [0x15] = 0x0f, [0x16] = 0x01, [0x17] = 0x11,
        [0x18] = 0x20, [0x19] = 0x09, [0x1a] = 0x0d, [0x1b] = 0x07,
        [0x1c] = 0x10, [0x1d] = 0x06,
        [0x1e] = 0x12, [0x1f] = 0x13, [0x20] = 0x14, [0x21] = 0x15,
        [0x22] = 0x17, [0x23] = 0x16, [0x24] = 0x1a, [0x25] = 0x1c,
        [0x26] = 0x19, [0x27] = 0x1d,
        [0x28] = 0x24, [0x29] = 0x35, [0x2a] = 0x33, [0x2b] = 0x30,
        [0x2c] = 0x31, [0x2d] = 0x1b, [0x2e] = 0x18, [0x2f] = 0x21,
        [0x30] = 0x1e, [0x31] = 0x2a, [0x33] = 0x29, [0x34] = 0x27,
        [0x35] = 0x32, [0x36] = 0x2b, [0x37] = 0x2f, [0x38] = 0x2c,
        [0x39] = 0x39,
        [0x3a] = 0x7a, [0x3b] = 0x78, [0x3c] = 0x63, [0x3d] = 0x76,
        [0x3e] = 0x60, [0x3f] = 0x61, [0x40] = 0x62, [0x41] = 0x64,
        [0x42] = 0x65, [0x43] = 0x6d, [0x44] = 0x67, [0x45] = 0x6f,
        [0x4a] = 0x73, [0x4b] = 0x74, [0x4c] = 0x75, [0x4d] = 0x77,
        [0x4e] = 0x79, [0x4f] = 0x7c, [0x50] = 0x7b, [0x51] = 0x7d,
        [0x52] = 0x7e,
    };
    if (h == 0x04) return 0;
    return map[h] ? map[h] : -1;
}

static CGEventFlags mods_to_flags(uint8_t m) {
    CGEventFlags f = 0;
    if (m & 0x11) f |= kCGEventFlagMaskControl;
    if (m & 0x22) f |= kCGEventFlagMaskShift;
    if (m & 0x44) f |= kCGEventFlagMaskAlternate;
    if (m & 0x88) f |= kCGEventFlagMaskCommand;
    return f;
}

static int in_keys(const uint8_t keys[6], uint8_t k) {
    for (int i = 0; i < 6; ++i) if (keys[i] == k) return 1;
    return 0;
}

int main(void) {
    io_connect_t ptr = open_hid("VMIAAbsolutePointer");
    io_connect_t kbd = open_hid("VMIAKeyboard");
    fprintf(stderr, "vmia_seamless_agent: started ptr=0x%x kbd=0x%x\n", ptr, kbd);
    fflush(stderr);
    if (!ptr && !kbd) return 1;

    uint8_t prev_ptr[8] = {0};
    int have_ptr = 0;
    uint8_t prev_kbd[8] = {0};
    int have_kbd = 0;
    uint64_t cb_serial = 0;
    NSInteger pb_change = -1;
    unsigned cb_ticks = 0;

    for (;;) {
        @autoreleasepool {
            if (ptr) {
                uint8_t rep[8] = {0};
                size_t len = 7;
                if (hid_get_report(ptr, rep, &len) == 0 && len >= 5) {
                    if (!have_ptr || memcmp(rep, prev_ptr, len) != 0) {
                        uint8_t btn = rep[0];
                        uint16_t rx = (uint16_t)(rep[1] | ((uint16_t)rep[2] << 8));
                        uint16_t ry = (uint16_t)(rep[3] | ((uint16_t)rep[4] << 8));
                        double dw = (double)CGDisplayPixelsWide(CGMainDisplayID());
                        double dh = (double)CGDisplayPixelsHigh(CGMainDisplayID());
                        if (dw < 1.0) dw = 1280.0;
                        if (dh < 1.0) dh = 720.0;
                        CGPoint pt = CGPointMake((rx / 32767.0) * dw, (ry / 32767.0) * dh);
                        if (have_ptr) {
                            if (memcmp(rep, prev_ptr, 5) != 0) {
                                CGWarpMouseCursorPosition(pt);
                                CGDisplayShowCursor(CGMainDisplayID());
                                uint8_t diff = btn ^ prev_ptr[0];
                                if (diff & 1) {
                                    CGEventRef ev = CGEventCreateMouseEvent(NULL,
                                        (btn & 1) ? kCGEventLeftMouseDown : kCGEventLeftMouseUp, pt, kCGMouseButtonLeft);
                                    if (ev) { CGEventPost(kCGHIDEventTap, ev); CFRelease(ev); }
                                } else if (diff & 2) {
                                    CGEventRef ev = CGEventCreateMouseEvent(NULL,
                                        (btn & 2) ? kCGEventRightMouseDown : kCGEventRightMouseUp, pt, kCGMouseButtonRight);
                                    if (ev) { CGEventPost(kCGHIDEventTap, ev); CFRelease(ev); }
                                } else if (diff & 4) {
                                    CGEventRef ev = CGEventCreateMouseEvent(NULL,
                                        (btn & 4) ? kCGEventOtherMouseDown : kCGEventOtherMouseUp, pt, kCGMouseButtonCenter);
                                    if (ev) { CGEventPost(kCGHIDEventTap, ev); CFRelease(ev); }
                                } else {
                                    CGEventType t = (btn & 1) ? kCGEventLeftMouseDragged :
                                                    (btn & 2) ? kCGEventRightMouseDragged : kCGEventMouseMoved;
                                    CGEventRef ev = CGEventCreateMouseEvent(NULL, t, pt, kCGMouseButtonLeft);
                                    if (ev) { CGEventPost(kCGHIDEventTap, ev); CFRelease(ev); }
                                }
                            }
                            if (len >= 7 && (rep[5] != prev_ptr[5] || rep[6] != prev_ptr[6])) {
                                int8_t dv = (int8_t)(rep[5] - prev_ptr[5]);
                                int8_t dh_s = (int8_t)(rep[6] - prev_ptr[6]);
                                CGEventRef ev = CGEventCreateScrollWheelEvent(NULL, kCGScrollEventUnitPixel, 2,
                                                                              -(int32_t)dv * 12, -(int32_t)dh_s * 12);
                                if (ev) { CGEventPost(kCGHIDEventTap, ev); CFRelease(ev); }
                            }
                        }
                        memcpy(prev_ptr, rep, len);
                        have_ptr = 1;
                    }
                }
            }
            if (kbd) {
                uint8_t rep[8] = {0};
                size_t len = 8;
                if (hid_get_report(kbd, rep, &len) == 0 && len >= 8) {
                    if (!have_kbd || memcmp(rep, prev_kbd, 8) != 0) {
                        if (have_kbd) {
                            CGEventFlags flags = mods_to_flags(rep[0]);
                            if (rep[0] != prev_kbd[0]) {
                                CGEventRef ev = CGEventCreate(NULL);
                                if (ev) {
                                    CGEventSetType(ev, kCGEventFlagsChanged);
                                    CGEventSetFlags(ev, flags);
                                    CGEventPost(kCGHIDEventTap, ev);
                                    CFRelease(ev);
                                }
                            }
                            for (int i = 2; i < 8; ++i) {
                                uint8_t k = prev_kbd[i];
                                if (k && !in_keys(rep + 2, k)) {
                                    int vk = hid_to_vk(k);
                                    if (vk >= 0) {
                                        CGEventRef ev = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)vk, false);
                                        if (ev) { CGEventSetFlags(ev, flags); CGEventPost(kCGHIDEventTap, ev); CFRelease(ev); }
                                    }
                                }
                            }
                            for (int i = 2; i < 8; ++i) {
                                uint8_t k = rep[i];
                                if (k && !in_keys(prev_kbd + 2, k)) {
                                    int vk = hid_to_vk(k);
                                    if (vk >= 0) {
                                        CGEventRef ev = CGEventCreateKeyboardEvent(NULL, (CGKeyCode)vk, true);
                                        if (ev) { CGEventSetFlags(ev, flags); CGEventPost(kCGHIDEventTap, ev); CFRelease(ev); }
                                    }
                                }
                            }
                        }
                        memcpy(prev_kbd, rep, 8);
                        have_kbd = 1;
                    }
                }
            }
            if (ptr && ++cb_ticks >= 20) {
                cb_ticks = 0;
                NSPasteboard *pb = [NSPasteboard generalPasteboard];
                char buf[4096];
                size_t blen = sizeof(buf);
                uint64_t next_serial = cb_serial, origin = 0;
                if (hid_clipboard_get(ptr, cb_serial, &next_serial, &origin, buf, &blen) == 0) {
                    cb_serial = next_serial;
                    if (origin == 1) {
                        NSString *s = [[NSString alloc] initWithBytes:buf length:blen encoding:NSUTF8StringEncoding];
                        if (s) {
                            [pb clearContents];
                            [pb setString:s forType:NSPasteboardTypeString];
                            pb_change = pb.changeCount;
                        }
                    }
                } else {
                    NSInteger cur = pb.changeCount;
                    if (pb_change >= 0 && cur != pb_change) {
                        pb_change = cur;
                        NSString *s = [pb stringForType:NSPasteboardTypeString];
                        if (s) {
                            const char *u = s.UTF8String;
                            if (u) hid_clipboard_set(ptr, u, strlen(u), &cb_serial);
                        }
                    } else if (pb_change < 0) {
                        pb_change = cur;
                    }
                }
            }
        }
        usleep(10000);
    }
}
