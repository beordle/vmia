#import "display_cocoa.h"

#import <Cocoa/Cocoa.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint32_t cocoa_now_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint32_t)((uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u);
}

// macOS virtual keyCode -> Linux evdev keycode (input-event-codes.h)
static uint32_t mac_keycode_to_linux(unsigned short kc) {
    static const uint16_t map[128] = {
        [0x00] = 30,  // A
        [0x01] = 31,  // S
        [0x02] = 32,  // D
        [0x03] = 33,  // F
        [0x04] = 35,  // H
        [0x05] = 34,  // G
        [0x06] = 44,  // Z
        [0x07] = 45,  // X
        [0x08] = 46,  // C
        [0x09] = 47,  // V
        [0x0B] = 48,  // B
        [0x0C] = 16,  // Q
        [0x0D] = 17,  // W
        [0x0E] = 18,  // E
        [0x0F] = 19,  // R
        [0x10] = 21,  // Y
        [0x11] = 20,  // T
        [0x12] = 2,   // 1
        [0x13] = 3,   // 2
        [0x14] = 4,   // 3
        [0x15] = 5,   // 4
        [0x16] = 7,   // 6
        [0x17] = 6,   // 5
        [0x18] = 13,  // =
        [0x19] = 10,  // 9
        [0x1A] = 8,   // 7
        [0x1B] = 12,  // -
        [0x1C] = 9,   // 8
        [0x1D] = 11,  // 0
        [0x1E] = 27,  // ]
        [0x1F] = 24,  // O
        [0x20] = 22,  // U
        [0x21] = 26,  // [
        [0x22] = 23,  // I
        [0x23] = 25,  // P
        [0x24] = 28,  // Return
        [0x25] = 38,  // L
        [0x26] = 36,  // J
        [0x27] = 40,  // '
        [0x28] = 37,  // K
        [0x29] = 39,  // ;
        [0x2A] = 43,  // backslash
        [0x2B] = 51,  // ,
        [0x2C] = 53,  // /
        [0x2D] = 49,  // N
        [0x2E] = 50,  // M
        [0x2F] = 52,  // .
        [0x30] = 15,  // Tab
        [0x31] = 57,  // Space
        [0x32] = 41,  // `
        [0x33] = 14,  // BackSpace
        [0x35] = 1,   // Escape
        [0x36] = 126, // Right Command -> Right Super
        [0x37] = 125, // Left Command -> Super
        [0x38] = 42,  // Left Shift
        [0x39] = 58,  // CapsLock
        [0x3A] = 56,  // Left Alt
        [0x3B] = 29,  // Left Control
        [0x3C] = 54,  // Right Shift
        [0x3D] = 100, // Right Alt
        [0x3E] = 97,  // Right Control
        [0x60] = 63,  // F5
        [0x61] = 64,  // F6
        [0x62] = 65,  // F7
        [0x63] = 61,  // F3
        [0x64] = 66,  // F8
        [0x65] = 67,  // F9
        [0x67] = 87,  // F11
        [0x6D] = 68,  // F10
        [0x6F] = 88,  // F12
        [0x72] = 110, // Insert
        [0x73] = 102, // Home
        [0x74] = 104, // PageUp
        [0x75] = 111, // Delete
        [0x76] = 62,  // F4
        [0x77] = 107, // End
        [0x78] = 60,  // F2
        [0x79] = 109, // PageDown
        [0x7A] = 59,  // F1
        [0x7B] = 105, // Left
        [0x7C] = 106, // Right
        [0x7D] = 108, // Down
        [0x7E] = 103, // Up
    };
    return kc < 128 ? map[kc] : 0;
}

static int is_non_text_keycode(unsigned short kc) {
    switch (kc) {
    case 0x24: // Return
    case 0x30: // Tab
    case 0x33: // BackSpace
    case 0x35: // Escape
    case 0x60: case 0x61: case 0x62: case 0x63: case 0x64: case 0x65:
    case 0x67: case 0x6D: case 0x6F: case 0x72: case 0x73: case 0x74:
    case 0x75: case 0x76: case 0x77: case 0x78: case 0x79: case 0x7A:
    case 0x7B: case 0x7C: case 0x7D: case 0x7E:
        return 1;
    default:
        return 0;
    }
}

static int mac_cmd_maps_to_ctrl(unsigned short kc) {
    switch (kc) {
    case 0x00: // A
    case 0x01: // S
    case 0x03: // F
    case 0x06: // Z
    case 0x07: // X
    case 0x08: // C
    case 0x09: // V
    case 0x0D: // W
    case 0x0F: // R
    case 0x10: // Y
    case 0x11: // T
    case 0x12: case 0x13: case 0x14: case 0x15: case 0x17: // 1..5
    case 0x16: case 0x1A: case 0x1C: case 0x19: case 0x1D: // 6..9, 0
    case 0x18: case 0x1B: // =, -
    case 0x1E: case 0x21: // ], [
    case 0x23: // P
    case 0x25: // L
    case 0x2D: // N
    case 0x33: // BackSpace
    case 0x7B: case 0x7C: // Left, Right
        return 1;
    default:
        return 0;
    }
}

static uint32_t mac_mods_to_xkb(NSEventModifierFlags f, uint32_t *locked, int map_cmd_to_ctrl) {
    uint32_t dep = 0;
    if (f & NSEventModifierFlagShift)   dep |= DISPLAY_MOD_SHIFT;
    if (f & NSEventModifierFlagControl) dep |= DISPLAY_MOD_CTRL;
    if (f & NSEventModifierFlagOption)  dep |= DISPLAY_MOD_ALT;
    if (f & NSEventModifierFlagCommand) dep |= map_cmd_to_ctrl ? DISPLAY_MOD_CTRL : DISPLAY_MOD_META;
    if (locked) *locked = (f & NSEventModifierFlagCapsLock) ? DISPLAY_MOD_LOCK : 0;
    return dep;
}

static int string_needs_ime_commit(NSString *str) {
    if (!str || str.length == 0) return 0;
    if (str.length > 1) return 1;
    unichar ch = [str characterAtIndex:0];
    return (ch >= 0x80 || ch < 0x20) ? 1 : 0;
}

@class VmiaWindowController;

enum { VMIA_MAX_FRAME_SLOTS = 32 };

typedef struct {
    uint32_t win_id;
    IOSurfaceRef surfs[2];
    int32_t surf_w;
    int32_t surf_h;
    int front_idx;
    int32_t pending_scale;
    int pending_alpha;
    int present_queued;
} VmiaFrameSlot;

struct CocoaDisplay {
    HostDisplayCallbacks cb;
    NSMutableDictionary<NSNumber *, VmiaWindowController *> *windows;
    id sys_event_monitor;
    char dump_png_path[512];
    int dumped_png;
    int stopped;
    int32_t scale;
    int32_t screen_w;
    int32_t screen_h;

    pthread_mutex_t frame_lock;
    VmiaFrameSlot slots[VMIA_MAX_FRAME_SLOTS];

    pthread_mutex_t clip_lock;
    char *clip_utf8;
    size_t clip_len;
    NSInteger last_pb_change_count;
};

static void sync_pasteboard_from_host_main(CocoaDisplay *d, int force_notify) {
    if (!d) return;
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    NSInteger cc = pb.changeCount;
    if (!force_notify && cc == d->last_pb_change_count) return;
    d->last_pb_change_count = cc;
    NSString *s = [pb stringForType:NSPasteboardTypeString];
    const char *utf8 = s ? [s UTF8String] : NULL;
    size_t len = utf8 ? strlen(utf8) : 0;
    pthread_mutex_lock(&d->clip_lock);
    free(d->clip_utf8);
    d->clip_utf8 = NULL;
    d->clip_len = 0;
    if (utf8 && len > 0) {
        d->clip_utf8 = malloc(len + 1);
        if (d->clip_utf8) {
            memcpy(d->clip_utf8, utf8, len + 1);
            d->clip_len = len;
        }
    }
    pthread_mutex_unlock(&d->clip_lock);
    if (len > 0 && d->cb.on_clipboard_changed)
        d->cb.on_clipboard_changed(d->cb.ctx);
}

static IOSurfaceRef create_bgra_iosurface(int32_t width, int32_t height) {
    size_t bpr = IOSurfaceAlignProperty(kIOSurfaceBytesPerRow, (size_t)width * 4u);
    size_t alloc_sz = IOSurfaceAlignProperty(kIOSurfaceAllocSize, bpr * (size_t)height);
    NSDictionary *props = @{
        (__bridge NSString *)kIOSurfaceWidth:           @(width),
        (__bridge NSString *)kIOSurfaceHeight:          @(height),
        (__bridge NSString *)kIOSurfaceBytesPerElement: @(4),
        (__bridge NSString *)kIOSurfaceBytesPerRow:     @(bpr),
        (__bridge NSString *)kIOSurfaceAllocSize:       @(alloc_sz),
        (__bridge NSString *)kIOSurfacePixelFormat:     @((uint32_t)'BGRA'),
    };
    return IOSurfaceCreate((__bridge CFDictionaryRef)props);
}

static void release_frame_slot_locked(VmiaFrameSlot *slot) {
    for (int i = 0; i < 2; ++i) {
        if (slot->surfs[i]) { CFRelease(slot->surfs[i]); slot->surfs[i] = NULL; }
    }
    slot->surf_w = 0;
    slot->surf_h = 0;
    slot->present_queued = 0;
    slot->win_id = 0;
}

// Borderless CSD windows (like Chromium) still need key/main focus on macOS.
@interface VmiaWindow : NSWindow {
@public
    BOOL _isPopup;
}
@end

@implementation VmiaWindow
- (BOOL)canBecomeKeyWindow { return !_isPopup; }
- (BOOL)canBecomeMainWindow { return !_isPopup; }
- (BOOL)performKeyEquivalent:(NSEvent *)event {
    const NSEventModifierFlags shortcut = NSEventModifierFlagCommand | NSEventModifierFlagShift |
                                          NSEventModifierFlagOption | NSEventModifierFlagControl;
    if ((event.modifierFlags & shortcut) == NSEventModifierFlagCommand &&
        [event.charactersIgnoringModifiers isEqualToString:@"m"] &&
        (self.styleMask & NSWindowStyleMaskMiniaturizable)) {
        [self miniaturize:nil];
        return YES;
    }
    return [super performKeyEquivalent:event];
}
@end

@interface VmiaSurfaceView : NSView <NSTextInputClient> {
@public
    CocoaDisplay *_display;
    uint32_t _winId;
    NSTrackingArea *_tracking;
    NSEventModifierFlags _lastMods;
    NSEvent *_lastMouseDown;
    BOOL _titlebarDragArmed;
    NSPoint _titlebarDownPt;
    NSMutableString *_markedText;
    NSRange _markedSelectedRange;
    BOOL _imeHandled;
    BOOL _hadMarkedBeforeEvent;
    NSRect _imeCursorRect;
}
@end

@implementation VmiaSurfaceView

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        _markedText = [[NSMutableString alloc] init];
        _markedSelectedRange = NSMakeRange(0, 0);
        _imeCursorRect = NSMakeRect(120, 60, 2, 20);
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }
- (BOOL)acceptsFirstMouse:(NSEvent *)event {
    (void)event;
    return YES;
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    _tracking = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                      NSTrackingActiveAlways | NSTrackingInVisibleRect)
               owner:self
            userInfo:nil];
    [self addTrackingArea:_tracking];
}

- (NSPoint)surfacePointForEvent:(NSEvent *)e {
    return [self convertPoint:e.locationInWindow fromView:nil];
}

- (void)mouseMoved:(NSEvent *)e {
    if (_display && _display->cb.on_pointer_motion) {
        NSPoint p = [self surfacePointForEvent:e];
        _display->cb.on_pointer_motion(_display->cb.ctx, _winId, p.x, p.y, cocoa_now_ms());
    }
}

- (void)mouseDragged:(NSEvent *)e {
    if (_titlebarDragArmed && _lastMouseDown) {
        NSPoint p = [self surfacePointForEvent:e];
        if (fabs(p.x - _titlebarDownPt.x) >= 4.0 || fabs(p.y - _titlebarDownPt.y) >= 4.0) {
            _titlebarDragArmed = NO;
            // performWindowDragWithEvent: consumes mouseUp: inside host WindowServer,
            // so release the guest's left button first to keep buttons_held balanced.
            [self sendButton:DISPLAY_BTN_LEFT pressed:0 event:e];
            [self.window performWindowDragWithEvent:_lastMouseDown];
            return;
        }
    }
    [self mouseMoved:e];
}
- (void)rightMouseDragged:(NSEvent *)e { [self mouseMoved:e]; }
- (void)otherMouseDragged:(NSEvent *)e { [self mouseMoved:e]; }

- (void)mouseExited:(NSEvent *)e {
    (void)e;
    if (_display && _display->cb.on_pointer_leave)
        _display->cb.on_pointer_leave(_display->cb.ctx, _winId);
}

- (void)sendButton:(uint32_t)btn pressed:(uint32_t)pressed event:(NSEvent *)e {
    [self mouseMoved:e];
    if (_display && _display->cb.on_pointer_button)
        _display->cb.on_pointer_button(_display->cb.ctx, _winId, btn, pressed, cocoa_now_ms());
}

- (void)mouseDown:(NSEvent *)e {
    _lastMouseDown = e;
    NSPoint p = [self surfacePointForEvent:e];
    _titlebarDownPt = p;
    VmiaWindow *vw = (VmiaWindow *)self.window;
    _titlebarDragArmed = (!(self.window.styleMask & NSWindowStyleMaskTitled) &&
                          !(vw && vw->_isPopup) && p.y < 52.0);
    if (_display) sync_pasteboard_from_host_main(_display, 0);
    if (self.window.isKeyWindow) [self.window makeFirstResponder:self];
    [self sendButton:DISPLAY_BTN_LEFT pressed:1 event:e];
}
- (void)mouseUp:(NSEvent *)e {
    _titlebarDragArmed = NO;
    [self sendButton:DISPLAY_BTN_LEFT pressed:0 event:e];
}
- (void)rightMouseDown:(NSEvent *)e {
    if (_display) sync_pasteboard_from_host_main(_display, 0);
    [self sendButton:DISPLAY_BTN_RIGHT  pressed:1 event:e];
}
- (void)rightMouseUp:(NSEvent *)e   { [self sendButton:DISPLAY_BTN_RIGHT  pressed:0 event:e]; }
- (void)otherMouseDown:(NSEvent *)e { [self sendButton:DISPLAY_BTN_MIDDLE pressed:1 event:e]; }
- (void)otherMouseUp:(NSEvent *)e   { [self sendButton:DISPLAY_BTN_MIDDLE pressed:0 event:e]; }

static uint32_t cocoa_phase_to_display(NSEventPhase phase) {
    switch (phase) {
    case NSEventPhaseBegan:      return DISPLAY_PHASE_BEGAN;
    case NSEventPhaseChanged:    return DISPLAY_PHASE_CHANGED;
    case NSEventPhaseEnded:      return DISPLAY_PHASE_ENDED;
    case NSEventPhaseCancelled:  return DISPLAY_PHASE_CANCELLED;
    case NSEventPhaseMayBegin:   return DISPLAY_PHASE_MAY_BEGIN;
    default:                     return DISPLAY_PHASE_NONE;
    }
}

static uint32_t cocoa_momentum_to_display(NSEventPhase phase) {
    switch (phase) {
    case NSEventPhaseBegan:   return 1;
    case NSEventPhaseChanged: return 2;
    case NSEventPhaseEnded:   return 3;
    default:                  return 0;
    }
}

- (void)scrollWheel:(NSEvent *)e {
    if (!_display) return;
    uint32_t t = cocoa_now_ms();
    if (_display->cb.on_scroll_precise) {
        int precise = e.hasPreciseScrollingDeltas ? 1 : 0;
        uint32_t phase = cocoa_phase_to_display(e.phase);
        uint32_t momentum = cocoa_momentum_to_display(e.momentumPhase);
        _display->cb.on_scroll_precise(_display->cb.ctx, _winId, e.scrollingDeltaX, e.scrollingDeltaY,
                                       phase, momentum, precise, t);
        return;
    }
    if (!_display->cb.on_pointer_axis) return;
    double mul = e.hasPreciseScrollingDeltas ? 1.0 : 12.0;
    if (_display->cb.on_scroll_phase &&
        (e.phase != NSEventPhaseNone || e.momentumPhase != NSEventPhaseNone)) {
        _display->cb.on_scroll_phase(_display->cb.ctx, _winId,
                                     -e.scrollingDeltaX * mul, -e.scrollingDeltaY * mul,
                                     (uint32_t)e.phase, (uint32_t)e.momentumPhase, t);
        return;
    }
    if (!_display->cb.on_pointer_axis) return;
    if (e.scrollingDeltaY != 0.0)
        _display->cb.on_pointer_axis(_display->cb.ctx, _winId, DISPLAY_AXIS_VERTICAL, -e.scrollingDeltaY * mul, t);
    if (e.scrollingDeltaX != 0.0)
        _display->cb.on_pointer_axis(_display->cb.ctx, _winId, DISPLAY_AXIS_HORIZONTAL, -e.scrollingDeltaX * mul, t);
}

- (void)magnifyWithEvent:(NSEvent *)e {
    if (_display && _display->cb.on_gesture_magnify)
        _display->cb.on_gesture_magnify(_display->cb.ctx, _winId, e.magnification, (uint32_t)e.phase, cocoa_now_ms());
    if (!_display || !_display->cb.on_gesture) return;
    _display->cb.on_gesture(_display->cb.ctx, _winId, DISPLAY_GESTURE_MAGNIFY,
                            e.magnification, 0, cocoa_phase_to_display(e.phase), cocoa_now_ms());
}

- (void)rotateWithEvent:(NSEvent *)e {
    if (_display && _display->cb.on_gesture_rotate)
        _display->cb.on_gesture_rotate(_display->cb.ctx, _winId, e.rotation, (uint32_t)e.phase, cocoa_now_ms());
    if (!_display || !_display->cb.on_gesture) return;
    _display->cb.on_gesture(_display->cb.ctx, _winId, DISPLAY_GESTURE_ROTATE,
                            e.rotation, 0, cocoa_phase_to_display(e.phase), cocoa_now_ms());
}

- (void)swipeWithEvent:(NSEvent *)e {
    if (!_display || !_display->cb.on_gesture) return;
    uint32_t mask = 0;
    if (e.deltaX > 0) mask = 8u;      // right
    else if (e.deltaX < 0) mask = 4u; // left
    else if (e.deltaY > 0) mask = 1u; // up
    else if (e.deltaY < 0) mask = 2u; // down
    if (!mask) return;
    _display->cb.on_gesture(_display->cb.ctx, _winId, DISPLAY_GESTURE_SWIPE,
                            1.0, mask, DISPLAY_PHASE_ENDED, cocoa_now_ms());
}

- (void)smartMagnifyWithEvent:(NSEvent *)e {
    (void)e;
    if (_display && _display->cb.on_gesture_smart_magnify)
        _display->cb.on_gesture_smart_magnify(_display->cb.ctx, _winId, cocoa_now_ms());
    if (!_display || !_display->cb.on_gesture) return;
    _display->cb.on_gesture(_display->cb.ctx, _winId, DISPLAY_GESTURE_SMART_MAGNIFY,
                            0.0, 0, DISPLAY_PHASE_NONE, cocoa_now_ms());
}

- (void)sendRawKey:(NSEvent *)e pressed:(uint32_t)pressed {
    if (!_display || !_display->cb.on_key) return;
    uint32_t lkc = mac_keycode_to_linux(e.keyCode);
    if (!lkc) return;
    // Remap Cmd+C/V/X/A/Z/W to Ctrl only for Linux/Wayland guest windows; macOS guest
    // windows (win_id >= 0x40000000) expect native Command shortcuts.
    int is_darwin_guest = (_winId >= 0x40000000u);
    int map_cmd = (!is_darwin_guest &&
                   (e.modifierFlags & NSEventModifierFlagCommand) &&
                   !(e.modifierFlags & NSEventModifierFlagControl) &&
                   mac_cmd_maps_to_ctrl(e.keyCode)) ? 1 : 0;
    if (pressed && e.keyCode == 0x09 &&
        (e.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl))) {
        // Ensure latest macOS NSPasteboard is advertised before Chromium processes Paste.
        sync_pasteboard_from_host_main(_display, 0);
    }
    uint32_t locked = 0;
    uint32_t dep = mac_mods_to_xkb(e.modifierFlags, &locked, map_cmd);
    _display->cb.on_key(_display->cb.ctx, _winId, lkc, pressed, dep, 0, locked, cocoa_now_ms());
}

- (void)keyDown:(NSEvent *)e {
    if ((e.modifierFlags & NSEventModifierFlagCommand) && e.keyCode == 0x0C) { // Cmd+Q
        if (_display && _display->cb.on_close)
            _display->cb.on_close(_display->cb.ctx, _winId);
        return;
    }
    BOOL hasShortcutMod = (e.modifierFlags & (NSEventModifierFlagControl | NSEventModifierFlagCommand | NSEventModifierFlagOption)) != 0;
    _hadMarkedBeforeEvent = (_markedText.length > 0);
    if (!_hadMarkedBeforeEvent && (hasShortcutMod || is_non_text_keycode(e.keyCode))) {
        [self sendRawKey:e pressed:1];
        return;
    }
    _imeHandled = NO;
    [self interpretKeyEvents:@[e]];
    if (!_imeHandled) {
        [self sendRawKey:e pressed:1];
    }
}

- (void)keyUp:(NSEvent *)e {
    if (_markedText.length > 0) return;
    [self sendRawKey:e pressed:0];
}

- (void)flagsChanged:(NSEvent *)e {
    if (!_display || !_display->cb.on_key) return;
    uint32_t lkc = mac_keycode_to_linux(e.keyCode);
    if (!lkc) return;
    NSEventModifierFlags now = e.modifierFlags;
    NSEventModifierFlags diff = now ^ _lastMods;
    _lastMods = now;
    uint32_t pressed = (now & diff) ? 1 : 0;
    uint32_t locked = 0;
    uint32_t dep = mac_mods_to_xkb(now, &locked, 0);
    _display->cb.on_key(_display->cb.ctx, _winId, lkc, pressed, dep, 0, locked, cocoa_now_ms());
}

// ============================================================================
// NSTextInputClient (macOS Chinese/CJK/Dead-key IME -> Wayland text-input-v3)
// ============================================================================

- (void)insertText:(id)aString replacementRange:(NSRange)replacementRange {
    (void)replacementRange;
    NSString *str = [aString isKindOfClass:[NSAttributedString class]]
        ? [(NSAttributedString *)aString string]
        : (NSString *)aString;
    BOOL wasMarked = (_markedText.length > 0 || _hadMarkedBeforeEvent);
    [_markedText setString:@""];
    _markedSelectedRange = NSMakeRange(0, 0);
    if (!str || str.length == 0) {
        if (wasMarked && _display && _display->cb.on_ime_preedit) {
            _display->cb.on_ime_preedit(_display->cb.ctx, _winId, "", 0, 0);
            _imeHandled = YES;
        }
        return;
    }
    if (wasMarked || string_needs_ime_commit(str)) {
        if (_display && _display->cb.on_ime_commit) {
            _display->cb.on_ime_commit(_display->cb.ctx, _winId, [str UTF8String]);
            _imeHandled = YES;
        }
    }
    // Single plain ASCII character outside IME composition falls through to sendRawKey
    // so both Wayland text-input apps and X11/non-IME apps work uniformly.
}

- (void)setMarkedText:(id)aString selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange {
    (void)replacementRange;
    NSString *str = [aString isKindOfClass:[NSAttributedString class]]
        ? [(NSAttributedString *)aString string]
        : (NSString *)aString;
    [_markedText setString:(str ? str : @"")];
    _markedSelectedRange = selectedRange;
    _imeHandled = YES;
    if (_display && _display->cb.on_ime_preedit) {
        const char *utf8 = [_markedText UTF8String];
        int32_t cbegin = 0, cend = 0;
        if (selectedRange.location <= _markedText.length) {
            NSString *prefix = [_markedText substringToIndex:selectedRange.location];
            cbegin = (int32_t)strlen([prefix UTF8String]);
            NSUInteger endIdx = selectedRange.location + selectedRange.length;
            if (endIdx > _markedText.length) endIdx = _markedText.length;
            NSString *prefixEnd = [_markedText substringToIndex:endIdx];
            cend = (int32_t)strlen([prefixEnd UTF8String]);
        }
        _display->cb.on_ime_preedit(_display->cb.ctx, _winId, utf8 ? utf8 : "", cbegin, cend);
    }
}

- (void)unmarkText {
    [_markedText setString:@""];
    _markedSelectedRange = NSMakeRange(0, 0);
    if (_display && _display->cb.on_ime_preedit)
        _display->cb.on_ime_preedit(_display->cb.ctx, _winId, "", 0, 0);
}

- (void)doCommandBySelector:(SEL)selector {
    (void)selector;
    // If IME did not consume the key (e.g. Backspace/Enter), let keyDown fall through to sendRawKey.
    if (_markedText.length > 0) _imeHandled = YES;
}

- (NSRange)selectedRange {
    return _markedText.length > 0 ? _markedSelectedRange : NSMakeRange(NSNotFound, 0);
}

- (NSRange)markedRange {
    return _markedText.length > 0 ? NSMakeRange(0, _markedText.length) : NSMakeRange(NSNotFound, 0);
}

- (BOOL)hasMarkedText {
    return _markedText.length > 0;
}

- (nullable NSAttributedString *)attributedSubstringForProposedRange:(NSRange)range
                                                        actualRange:(nullable NSRangePointer)actualRange {
    (void)range;
    (void)actualRange;
    return nil;
}

- (NSArray<NSAttributedStringKey> *)validAttributesForMarkedText {
    return @[];
}

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(nullable NSRangePointer)actualRange {
    (void)range;
    (void)actualRange;
    NSRect inWin = [self convertRect:_imeCursorRect toView:nil];
    return [self.window convertRectToScreen:inWin];
}

- (NSUInteger)characterIndexForPoint:(NSPoint)point {
    (void)point;
    return 0;
}

@end

@interface VmiaWindowController : NSObject <NSWindowDelegate> {
@public
    CocoaDisplay *_display;
    uint32_t _winId;
    NSWindow *_window;
    VmiaSurfaceView *_view;
    BOOL _maximized;
    BOOL _applyingGuestSize;
    BOOL _guestResizeGesture;
    HostWindowSizeLimits _sizeLimits;
    NSRect _savedFrame;
}
- (void)notifySizeChange:(BOOL)resizing;
- (NSSize)constrainedContentSize:(NSSize)size;
- (void)applyMaximized:(BOOL)maximized;
- (void)applyWindowPolicy:(HostWindowPolicy)policy;
@end

@implementation VmiaWindowController

- (void)windowDidBecomeKey:(NSNotification *)n {
    (void)n;
    if (_display) {
        sync_pasteboard_from_host_main(_display, 0);
        if (_display->cb.on_focus)
            _display->cb.on_focus(_display->cb.ctx, _winId, 1);
    }
}

- (void)windowDidResignKey:(NSNotification *)n {
    (void)n;
    if (_display && _display->cb.on_focus)
        _display->cb.on_focus(_display->cb.ctx, _winId, 0);
}

- (void)notifySizeChange:(BOOL)resizing {
    if (_display && _display->cb.on_configure && _view) {
        NSSize sz = _view.bounds.size;
        _display->cb.on_configure(_display->cb.ctx, _winId, (int32_t)sz.width, (int32_t)sz.height,
                                  _maximized ? 1 : 0, resizing ? 1 : 0);
    }
}

- (NSSize)constrainedContentSize:(NSSize)size {
    HostWindowSizeLimits limits = _sizeLimits;
    return NSMakeSize(host_constrain_window_dimension(size.width, MAX(1, limits.min_width), limits.max_width),
                      host_constrain_window_dimension(size.height, MAX(1, limits.min_height), limits.max_height));
}

- (NSSize)windowWillResize:(NSWindow *)window toSize:(NSSize)frameSize {
    if (!window.inLiveResize || _applyingGuestSize) return frameSize;
    if (_maximized) return window.frame.size;
    NSRect content = [window contentRectForFrameRect:(NSRect){NSZeroPoint, frameSize}];
    content.size = [self constrainedContentSize:content.size];
    return [window frameRectForContentRect:content].size;
}

- (void)windowWillStartLiveResize:(NSNotification *)n {
    (void)n;
    [self notifySizeChange:YES];
}

- (void)windowDidResize:(NSNotification *)n {
    (void)n;
    if (!_applyingGuestSize && !_guestResizeGesture) [self notifySizeChange:_window.inLiveResize];
}

- (void)windowDidEndLiveResize:(NSNotification *)n {
    (void)n;
    [self notifySizeChange:NO];
}

- (BOOL)canZoom {
    HostWindowSizeLimits limits = _sizeLimits;
    BOOL fixed = limits.max_width && limits.max_width == limits.min_width &&
                 limits.max_height && limits.max_height == limits.min_height;
    return (_window.styleMask & NSWindowStyleMaskResizable) && !fixed;
}

- (void)applyMaximized:(BOOL)maximized {
    if (_maximized != maximized) {
        NSRect frame = _savedFrame;
        if (maximized) {
            NSScreen *screen = _window.screen ?: NSScreen.mainScreen;
            _savedFrame = _window.frame;
            frame = screen ? screen.visibleFrame : _savedFrame;
        }
        _maximized = maximized;
        if (!NSIsEmptyRect(frame) && !NSEqualRects(_window.frame, frame)) {
            _applyingGuestSize = YES;
            [_window setFrame:frame display:YES animate:NO];
            _applyingGuestSize = NO;
        }
    }
    // Report the actual geometry even when the requested state leaves the frame unchanged.
    [self notifySizeChange:NO];
}

- (void)zoomWindow:(id)sender {
    (void)sender;
    if ([self canZoom]) [self applyMaximized:!_maximized];
}

- (BOOL)windowShouldZoom:(NSWindow *)window toFrame:(NSRect)newFrame {
    (void)window;
    (void)newFrame;
    [self zoomWindow:nil];
    return NO;
}

- (void)applyWindowPolicy:(HostWindowPolicy)policy {
    VmiaWindow *win = (VmiaWindow *)_window;
    if (win->_isPopup) return;
    _sizeLimits = policy.limits;
    NSWindowStyleMask style = win.styleMask & ~NSWindowStyleMaskResizable;
    if (policy.native_resize) style |= NSWindowStyleMaskResizable;
    if (style != win.styleMask) {
        _applyingGuestSize = YES;
        win.styleMask = style;
        _applyingGuestSize = NO;
    }
    NSButton *zoom = [win standardWindowButton:NSWindowZoomButton];
    zoom.target = self;
    zoom.action = @selector(zoomWindow:);
    zoom.enabled = [self canZoom];
}

- (void)windowWillMiniaturize:(NSNotification *)n {
    (void)n;
    if (_display && _display->cb.on_minimized)
        _display->cb.on_minimized(_display->cb.ctx, _winId, 1);
}

- (void)windowDidDeminiaturize:(NSNotification *)n {
    (void)n;
    if (_display && _display->cb.on_minimized)
        _display->cb.on_minimized(_display->cb.ctx, _winId, 0);
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    if (_display && _display->cb.on_close)
        _display->cb.on_close(_display->cb.ctx, _winId);
    return YES;
}

@end

// ============================================================================
// HAL Implementation
// ============================================================================

static int hal_win_create(void *ctx, uint32_t win_id, int32_t width, int32_t height,
                          const char *title, int borderless, HostPopupPlacement popup, HostWindowPolicy policy) {
    CocoaDisplay *d = ctx;
    if (!d) return -1;
    char *title_copy = strdup(title ? title : "VMIA");
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            NSWindowStyleMask style = borderless ? NSWindowStyleMaskBorderless
                                                 : NSWindowStyleMaskTitled | NSWindowStyleMaskClosable;
            if (!popup.parent_id) {
                style |= NSWindowStyleMaskMiniaturizable;
                if (policy.native_resize) style |= NSWindowStyleMaskResizable;
            }
            NSRect rect = NSMakeRect(120, 120, width > 0 ? width : 640, height > 0 ? height : 480);
            VmiaWindow *win = [[VmiaWindow alloc] initWithContentRect:rect
                                                            styleMask:style
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
            win->_isPopup = popup.parent_id != 0;
            win.title = [NSString stringWithUTF8String:title_copy ? title_copy : "VMIA"];
            win.releasedWhenClosed = NO;
            if (borderless) {
                win.opaque = NO;
                win.backgroundColor = [NSColor clearColor];
                win.hasShadow = popup.parent_id ? NO : YES;
            }

            VmiaSurfaceView *view = [[VmiaSurfaceView alloc] initWithFrame:NSMakeRect(0, 0, rect.size.width, rect.size.height)];
            view->_display = d;
            view->_winId = win_id;
            view.wantsLayer = YES;
            view.layer.contentsGravity = kCAGravityResize;
            view.layer.contentsScale = (CGFloat)(d->scale > 0 ? d->scale : 1);
            win.contentView = view;

            VmiaWindowController *ctrl = [[VmiaWindowController alloc] init];
            ctrl->_display = d;
            ctrl->_winId = win_id;
            ctrl->_window = win;
            ctrl->_view = view;
            [ctrl applyWindowPolicy:policy];
            win.delegate = ctrl;

            d->windows[@(win_id)] = ctrl;
            if (popup.parent_id) {
                VmiaWindowController *parent = d->windows[@(popup.parent_id)];
                if (parent) {
                    NSRect content = [parent->_window contentRectForFrameRect:parent->_window.frame];
                    [win setFrameTopLeftPoint:NSMakePoint(NSMinX(content) + popup.x,
                                                         NSMaxY(content) - popup.y)];
                    [parent->_window addChildWindow:win ordered:NSWindowAbove];
                    [win orderFront:nil];
                }
            } else {
                [win center];
                [win makeKeyAndOrderFront:nil];
                [win orderFrontRegardless];
                [win makeFirstResponder:view];
                [NSApp activateIgnoringOtherApps:YES];
            }
        }
        free(title_copy);
    });
    return 0;
}

static void hal_win_destroy(void *ctx, uint32_t win_id) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    pthread_mutex_lock(&d->frame_lock);
    for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
        if (d->slots[i].win_id == win_id) {
            release_frame_slot_locked(&d->slots[i]);
            break;
        }
    }
    pthread_mutex_unlock(&d->frame_lock);
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl) {
                ctrl->_display = NULL;
                ctrl->_view->_display = NULL;
                ctrl->_window.delegate = nil;
                [ctrl->_window.parentWindow removeChildWindow:ctrl->_window];
                [ctrl->_window close];
                [d->windows removeObjectForKey:@(win_id)];
            }
        }
    });
}

static void hal_win_set_title(void *ctx, uint32_t win_id, const char *title) {
    CocoaDisplay *d = ctx;
    if (!d || !title) return;
    char *copy = strdup(title);
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl && copy)
                ctrl->_window.title = [NSString stringWithUTF8String:copy];
        }
        free(copy);
    });
}

static void hal_win_set_policy(void *ctx, uint32_t win_id, HostWindowPolicy policy) {
    CocoaDisplay *d = ctx;
    dispatch_async(dispatch_get_main_queue(), ^{
        [d->windows[@(win_id)] applyWindowPolicy:policy];
    });
}

static void hal_win_set_content_size(void *ctx, uint32_t win_id, int32_t width, int32_t height) {
    CocoaDisplay *d = ctx;
    dispatch_async(dispatch_get_main_queue(), ^{
        VmiaWindowController *ctrl = d->windows[@(win_id)];
        NSWindow *win = ctrl ? ctrl->_window : nil;
        if (!win || win.inLiveResize || ctrl->_guestResizeGesture || ctrl->_maximized) return;
        NSRect oldFrame = win.frame;
        NSRect frame = [win frameRectForContentRect:NSMakeRect(0, 0, width, height)];
        frame.origin = NSMakePoint(oldFrame.origin.x, NSMaxY(oldFrame) - frame.size.height);
        if (!NSEqualRects(oldFrame, frame)) {
            ctrl->_applyingGuestSize = YES;
            [win setFrame:frame display:YES animate:NO];
            ctrl->_applyingGuestSize = NO;
        }
    });
}

static void hal_win_set_position(void *ctx, uint32_t win_id, int32_t x, int32_t y) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl) {
                NSWindow *parent = ctrl->_window.parentWindow;
                if (parent) {
                    NSRect content = [parent contentRectForFrameRect:parent.frame];
                    [ctrl->_window setFrameTopLeftPoint:NSMakePoint(NSMinX(content) + x, NSMaxY(content) - y)];
                    return;
                }
                NSScreen *scr = [NSScreen mainScreen];
                CGFloat sh = scr ? scr.frame.size.height : 900.0;
                [ctrl->_window setFrameTopLeftPoint:NSMakePoint(x, sh - y)];
            }
        }
    });
}

static void hal_win_begin_move(void *ctx, uint32_t win_id) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            NSEvent *event = ctrl && ctrl->_view ? ctrl->_view->_lastMouseDown : nil;
            if (event.clickCount == 1 && (NSEvent.pressedMouseButtons & 1u)) {
                [ctrl->_window performWindowDragWithEvent:event];
            }
        }
    });
}

static void hal_win_begin_resize(void *ctx, uint32_t win_id, uint32_t edges) {
    CocoaDisplay *d = ctx;
    if (!d || edges == 0) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (!ctrl || !ctrl->_window || !ctrl->_view || ctrl->_maximized ||
                ctrl->_window.inLiveResize || ctrl->_guestResizeGesture || !(NSEvent.pressedMouseButtons & 1u)) return;
            NSWindow *win = ctrl->_window;
            NSPoint startMouse = [NSEvent mouseLocation];
            NSRect startFrame = win.frame;
            uint32_t lastCfgMs = 0;

            if ((edges & (DISPLAY_EDGE_LEFT | DISPLAY_EDGE_RIGHT)) &&
                !(edges & (DISPLAY_EDGE_TOP | DISPLAY_EDGE_BOTTOM))) {
                [[NSCursor resizeLeftRightCursor] push];
            } else if ((edges & (DISPLAY_EDGE_TOP | DISPLAY_EDGE_BOTTOM)) &&
                       !(edges & (DISPLAY_EDGE_LEFT | DISPLAY_EDGE_RIGHT))) {
                [[NSCursor resizeUpDownCursor] push];
            } else {
                [[NSCursor crosshairCursor] push];
            }

            ctrl->_guestResizeGesture = YES;
            [ctrl notifySizeChange:YES];
            for (;;) {
                NSEvent *ev = [win nextEventMatchingMask:(NSEventMaskLeftMouseDragged | NSEventMaskLeftMouseUp)
                                               untilDate:[NSDate distantFuture]
                                                  inMode:NSEventTrackingRunLoopMode
                                                 dequeue:YES];
                if (!ev) break;
                NSPoint cur = [NSEvent mouseLocation];
                CGFloat dx = cur.x - startMouse.x;
                CGFloat dy = cur.y - startMouse.y; // macOS screen Y increases upward
                NSRect nf = startFrame;

                if (edges & DISPLAY_EDGE_RIGHT) nf.size.width += dx;
                if (edges & DISPLAY_EDGE_LEFT) nf.size.width -= dx;
                if (edges & DISPLAY_EDGE_TOP) nf.size.height += dy;
                if (edges & DISPLAY_EDGE_BOTTOM) nf.size.height -= dy;

                NSRect content = [win contentRectForFrameRect:nf];
                NSSize limited = [ctrl constrainedContentSize:content.size];
                if (edges & (DISPLAY_EDGE_LEFT | DISPLAY_EDGE_RIGHT)) content.size.width = limited.width;
                if (edges & (DISPLAY_EDGE_TOP | DISPLAY_EDGE_BOTTOM)) content.size.height = limited.height;
                nf = [win frameRectForContentRect:content];
                if (edges & DISPLAY_EDGE_LEFT) nf.origin.x = NSMaxX(startFrame) - NSWidth(nf);
                if (edges & DISPLAY_EDGE_BOTTOM) nf.origin.y = NSMaxY(startFrame) - NSHeight(nf);

                if (!NSEqualRects(win.frame, nf)) [win setFrame:nf display:YES animate:NO];
                if (ev.type == NSEventTypeLeftMouseUp) break;
                uint32_t now = cocoa_now_ms();
                if ((uint32_t)(now - lastCfgMs) >= 16u) {
                    lastCfgMs = now;
                    [ctrl notifySizeChange:YES];
                }
            }
            [NSCursor pop];
            ctrl->_guestResizeGesture = NO;
            [ctrl notifySizeChange:NO];
            if (d->cb.on_pointer_button)
                d->cb.on_pointer_button(d->cb.ctx, win_id, DISPLAY_BTN_LEFT, 0, cocoa_now_ms());
        }
    });
}

static void hal_win_minimize(void *ctx, uint32_t win_id) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl && ctrl->_window) [ctrl->_window miniaturize:nil];
        }
    });
}

static void hal_win_set_maximized(void *ctx, uint32_t win_id, int maximized) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [d->windows[@(win_id)] applyMaximized:maximized != 0];
    });
}

static void hal_win_set_ime_cursor_rect(void *ctx, uint32_t win_id, int32_t x, int32_t y, int32_t w, int32_t h) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl && ctrl->_view) {
                ctrl->_view->_imeCursorRect = NSMakeRect(x, y, w > 0 ? w : 2, h > 0 ? h : 20);
            }
        }
    });
}

static void dump_iosurface_png(IOSurfaceRef surf, int has_alpha, const char *path_cstr) {
    if (!surf || !path_cstr || !*path_cstr) return;
    if (IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) return;
    size_t w = IOSurfaceGetWidth(surf);
    size_t h = IOSurfaceGetHeight(surf);
    size_t bpr = IOSurfaceGetBytesPerRow(surf);
    const void *base = IOSurfaceGetBaseAddress(surf);
    if (base && w > 0 && h > 0) {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, base, bpr * h, NULL);
        CGBitmapInfo bmi = (CGBitmapInfo)kCGBitmapByteOrder32Little |
            (has_alpha ? (CGBitmapInfo)kCGImageAlphaPremultipliedFirst
                       : (CGBitmapInfo)kCGImageAlphaNoneSkipFirst);
        CGImageRef img = CGImageCreate(w, h, 8, 32, bpr, cs, bmi, prov, NULL, false, kCGRenderingIntentDefault);
        if (img) {
            NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:img];
            NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            if (png) [png writeToFile:[NSString stringWithUTF8String:path_cstr] atomically:YES];
            CGImageRelease(img);
        }
        CGDataProviderRelease(prov);
        CGColorSpaceRelease(cs);
    }
    IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
}

static void hal_win_present_argb(void *ctx, uint32_t win_id, const void *pixels,
                                 int32_t width, int32_t height, int32_t stride,
                                 int32_t scale, int has_alpha) {
    CocoaDisplay *d = ctx;
    if (!d || !pixels || width <= 0 || height <= 0 || stride < width * 4) return;
    int32_t eff_scale = scale > 0 ? scale : 1;

    pthread_mutex_lock(&d->frame_lock);
    VmiaFrameSlot *slot = NULL;
    for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
        if (d->slots[i].win_id == win_id) { slot = &d->slots[i]; break; }
    }
    if (!slot) {
        for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
            if (d->slots[i].win_id == 0) { slot = &d->slots[i]; slot->win_id = win_id; break; }
        }
    }
    if (!slot) { pthread_mutex_unlock(&d->frame_lock); return; }

    if (!slot->surfs[0] || !slot->surfs[1] || slot->surf_w != width || slot->surf_h != height) {
        for (int i = 0; i < 2; ++i) {
            if (slot->surfs[i]) { CFRelease(slot->surfs[i]); slot->surfs[i] = NULL; }
        }
        slot->surfs[0] = create_bgra_iosurface(width, height);
        slot->surfs[1] = create_bgra_iosurface(width, height);
        slot->surf_w = width;
        slot->surf_h = height;
        slot->front_idx = 0;
    }

    int back = 1 - slot->front_idx;
    IOSurfaceRef surf = slot->surfs[back];
    if (!surf) { pthread_mutex_unlock(&d->frame_lock); return; }
    CFRetain(surf);
    pthread_mutex_unlock(&d->frame_lock);

    if (IOSurfaceLock(surf, 0, NULL) == kIOReturnSuccess) {
        uint8_t *dst = (uint8_t *)IOSurfaceGetBaseAddress(surf);
        size_t dst_stride = IOSurfaceGetBytesPerRow(surf);
        const uint8_t *src = (const uint8_t *)pixels;
        size_t row_bytes = (size_t)width * 4u;
        if (!has_alpha) {
            // The X byte in an XRGB buffer can be zero. Core Animation consumes BGRA.
            for (int32_t y = 0; y < height; ++y) {
                uint8_t *dst_row = dst + (size_t)y * dst_stride;
                const uint8_t *src_row = src + (size_t)y * (size_t)stride;
                for (size_t x = 0; x < row_bytes; x += sizeof(uint32_t)) {
                    uint32_t pixel;
                    memcpy(&pixel, src_row + x, sizeof(pixel));
                    pixel |= 0xff000000u;
                    memcpy(dst_row + x, &pixel, sizeof(pixel));
                }
            }
        } else if (dst_stride == row_bytes && (size_t)stride == row_bytes) {
            memcpy(dst, src, row_bytes * (size_t)height);
        } else {
            for (int32_t y = 0; y < height; ++y)
                memcpy(dst + (size_t)y * dst_stride, src + (size_t)y * (size_t)stride, row_bytes);
        }
        IOSurfaceUnlock(surf, 0, NULL);
    }
    CFRelease(surf);

    int need_dispatch = 0;
    pthread_mutex_lock(&d->frame_lock);
    if (slot->win_id == win_id && slot->surf_w == width && slot->surf_h == height) {
        slot->front_idx = back;
        slot->pending_scale = eff_scale;
        slot->pending_alpha = has_alpha;
        if (!slot->present_queued) {
            slot->present_queued = 1;
            need_dispatch = 1;
        }
    }
    pthread_mutex_unlock(&d->frame_lock);

    if (!need_dispatch) return;

    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            IOSurfaceRef front = NULL;
            int32_t sc = 1;
            int alpha = 0;
            pthread_mutex_lock(&d->frame_lock);
            for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
                if (d->slots[i].win_id == win_id) {
                    d->slots[i].present_queued = 0;
                    front = d->slots[i].surfs[d->slots[i].front_idx];
                    if (front) CFRetain(front);
                    sc = d->slots[i].pending_scale;
                    alpha = d->slots[i].pending_alpha;
                    break;
                }
            }
            pthread_mutex_unlock(&d->frame_lock);
            if (!front) return;

            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl && ctrl->_view && ctrl->_view.layer) {
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                ctrl->_view.layer.contentsScale = (CGFloat)(sc > 0 ? sc : 1);
                ctrl->_view.layer.opaque = alpha ? NO : YES;
                ctrl->_view.layer.contents = (__bridge id)front;
                [CATransaction commit];
            }

            if (d->dump_png_path[0]) {
                dump_iosurface_png(front, alpha, d->dump_png_path);
                d->dumped_png = 1;
            }
            CFRelease(front);
        }
    });
}

static void hal_clipboard_set_text(void *ctx, const char *utf8, size_t len) {
    CocoaDisplay *d = ctx;
    if (!d || !utf8 || len == 0) return;
    char *copy = malloc(len + 1);
    if (!copy) return;
    memcpy(copy, utf8, len);
    copy[len] = '\0';

    pthread_mutex_lock(&d->clip_lock);
    free(d->clip_utf8);
    d->clip_utf8 = malloc(len + 1);
    if (d->clip_utf8) {
        memcpy(d->clip_utf8, copy, len + 1);
        d->clip_len = len;
    } else {
        d->clip_len = 0;
    }
    pthread_mutex_unlock(&d->clip_lock);

    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            NSString *str = [[NSString alloc] initWithBytes:copy length:len encoding:NSUTF8StringEncoding];
            if (str) {
                NSPasteboard *pb = [NSPasteboard generalPasteboard];
                [pb clearContents];
                [pb setString:str forType:NSPasteboardTypeString];
                d->last_pb_change_count = pb.changeCount;
            }
        }
        free(copy);
    });
}

static char *hal_clipboard_get_text(void *ctx, size_t *out_len) {
    CocoaDisplay *d = ctx;
    if (out_len) *out_len = 0;
    if (!d) return NULL;
    char *res = NULL;
    pthread_mutex_lock(&d->clip_lock);
    if (d->clip_utf8 && d->clip_len > 0) {
        res = malloc(d->clip_len + 1);
        if (res) {
            memcpy(res, d->clip_utf8, d->clip_len + 1);
            if (out_len) *out_len = d->clip_len;
        }
    }
    pthread_mutex_unlock(&d->clip_lock);
    return res;
}

static void hal_open_url(void *ctx, const char *url) {
    (void)ctx;
    if (!url) return;
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) return;
    char *copy = strdup(url);
    if (!copy) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            NSString *str = [NSString stringWithUTF8String:copy];
            NSURL *nsurl = str ? [NSURL URLWithString:str] : nil;
            if (nsurl) [[NSWorkspace sharedWorkspace] openURL:nsurl];
        }
        free(copy);
    });
}

static int32_t hal_get_scale(void *ctx) {
    CocoaDisplay *d = ctx;
    return (d && d->scale > 0) ? d->scale : 1;
}

static void hal_get_screen_size(void *ctx, int32_t *width, int32_t *height) {
    CocoaDisplay *d = ctx;
    *width  = (d && d->screen_w > 0) ? d->screen_w : 1440;
    *height = (d && d->screen_h > 0) ? d->screen_h : 900;
}

// ============================================================================
// Public CocoaDisplay API
// ============================================================================

CocoaDisplay *cocoa_display_create(const char *dump_png) {
    CocoaDisplay *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    pthread_mutex_init(&d->frame_lock, NULL);
    pthread_mutex_init(&d->clip_lock, NULL);
    d->last_pb_change_count = -1;
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        d->windows = [[NSMutableDictionary alloc] init];

        NSScreen *scr = [NSScreen mainScreen];
        CGFloat bsf = scr ? scr.backingScaleFactor : 1.0;
        d->scale = (int32_t)llround(bsf);
        if (d->scale < 1) d->scale = 1;
        const char *scale_env = getenv("VMIA_SCALE");
        if (scale_env && atoi(scale_env) >= 1) d->scale = atoi(scale_env);
        if (scr) {
            d->screen_w = (int32_t)scr.visibleFrame.size.width;
            d->screen_h = (int32_t)scr.visibleFrame.size.height;
        } else {
            d->screen_w = 1440;
            d->screen_h = 900;
        }

        if (dump_png && *dump_png) snprintf(d->dump_png_path, sizeof(d->dump_png_path), "%s", dump_png);
        sync_pasteboard_from_host_main(d, 1);
    }
    return d;
}

static int cocoa_media_key_to_hid(int keyCode, uint16_t *outPage, uint16_t *outUsage) {
    switch (keyCode) {
    case 0:  *outPage = 0x0c; *outUsage = 0x00e9; return 1; // NX_KEYTYPE_SOUND_UP
    case 1:  *outPage = 0x0c; *outUsage = 0x00ea; return 1; // NX_KEYTYPE_SOUND_DOWN
    case 2:  *outPage = 0x0c; *outUsage = 0x006f; return 1; // NX_KEYTYPE_BRIGHTNESS_UP
    case 3:  *outPage = 0x0c; *outUsage = 0x0070; return 1; // NX_KEYTYPE_BRIGHTNESS_DOWN
    case 7:  *outPage = 0x0c; *outUsage = 0x00e2; return 1; // NX_KEYTYPE_MUTE
    case 14: *outPage = 0x0c; *outUsage = 0x00b8; return 1; // NX_KEYTYPE_EJECT
    case 16: *outPage = 0x0c; *outUsage = 0x00cd; return 1; // NX_KEYTYPE_PLAY
    case 17:
    case 19: *outPage = 0x0c; *outUsage = 0x00b5; return 1; // NX_KEYTYPE_NEXT / FAST
    case 18:
    case 20: *outPage = 0x0c; *outUsage = 0x00b6; return 1; // NX_KEYTYPE_PREVIOUS / REWIND
    case 21: *outPage = 0xff01; *outUsage = 0x0009; return 1; // NX_KEYTYPE_ILLUMINATION_UP
    case 22: *outPage = 0xff01; *outUsage = 0x0008; return 1; // NX_KEYTYPE_ILLUMINATION_DOWN
    default: return 0;
    }
}

void cocoa_display_set_callbacks(CocoaDisplay *d, const HostDisplayCallbacks *cb) {
    if (!d || !cb) return;
    d->cb = *cb;
    if (d->cb.on_consumer_key && !d->sys_event_monitor) {
        d->sys_event_monitor = [NSEvent addLocalMonitorForEventsMatchingMask:NSEventMaskSystemDefined
            handler:^NSEvent *(NSEvent *e) {
                if (e.type == NSEventTypeSystemDefined && e.subtype == 8 && d->cb.on_consumer_key && [NSApp keyWindow]) {
                    int keyCode = (int)((e.data1 & 0xFFFF0000) >> 16);
                    int keyFlags = (int)(e.data1 & 0x0000FFFF);
                    int state = (keyFlags & 0xFF00) >> 8;
                    if (state == 0x0A || state == 0x0B) {
                        uint16_t page = 0, usage = 0;
                        if (cocoa_media_key_to_hid(keyCode, &page, &usage)) {
                            d->cb.on_consumer_key(d->cb.ctx, 1, page, usage, state == 0x0A ? 1u : 0u, cocoa_now_ms());
                            return nil;
                        }
                    }
                }
                return e;
            }];
    }
}

HostDisplayHal cocoa_display_hal(CocoaDisplay *d) {
    return (HostDisplayHal){
        .ctx                     = d,
        .win_create              = hal_win_create,
        .win_destroy             = hal_win_destroy,
        .win_set_title           = hal_win_set_title,
        .win_set_policy          = hal_win_set_policy,
        .win_set_content_size    = hal_win_set_content_size,
        .win_set_position        = hal_win_set_position,
        .win_begin_move          = hal_win_begin_move,
        .win_begin_resize        = hal_win_begin_resize,
        .win_minimize            = hal_win_minimize,
        .win_set_maximized       = hal_win_set_maximized,
        .win_set_ime_cursor_rect = hal_win_set_ime_cursor_rect,
        .win_present_argb        = hal_win_present_argb,
        .get_scale               = hal_get_scale,
        .get_screen_size         = hal_get_screen_size,
        .clipboard_set_text      = hal_clipboard_set_text,
        .clipboard_get_text      = hal_clipboard_get_text,
        .open_url                = hal_open_url,
    };
}

void cocoa_display_run(CocoaDisplay *d) {
    if (!d) return;
    @autoreleasepool {
        [NSApp finishLaunching];
        [NSApp run];
    }
}

void cocoa_display_stop(CocoaDisplay *d) {
    if (!d || d->stopped) return;
    d->stopped = 1;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            [NSApp stop:nil];
            NSEvent *wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                               location:NSZeroPoint
                                          modifierFlags:0
                                              timestamp:0
                                           windowNumber:0
                                                context:nil
                                                subtype:0
                                                  data1:0
                                                  data2:0];
            [NSApp postEvent:wake atStart:YES];
        }
    });
}

void cocoa_display_destroy(CocoaDisplay *d) {
    if (!d) return;
    @autoreleasepool {
        if (d->sys_event_monitor) {
            [NSEvent removeMonitor:d->sys_event_monitor];
            d->sys_event_monitor = nil;
        }
        for (NSNumber *key in [d->windows allKeys]) {
            VmiaWindowController *ctrl = d->windows[key];
            ctrl->_display = NULL;
            ctrl->_view->_display = NULL;
            ctrl->_window.delegate = nil;
            [ctrl->_window close];
        }
        [d->windows removeAllObjects];
        d->windows = nil;
    }
    pthread_mutex_lock(&d->frame_lock);
    for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i)
        release_frame_slot_locked(&d->slots[i]);
    pthread_mutex_unlock(&d->frame_lock);
    pthread_mutex_destroy(&d->frame_lock);
    pthread_mutex_lock(&d->clip_lock);
    free(d->clip_utf8);
    d->clip_utf8 = NULL;
    pthread_mutex_unlock(&d->clip_lock);
    pthread_mutex_destroy(&d->clip_lock);
    free(d);
}

static void free_pixel_data(void *info, const void *data, size_t size) {
    (void)info;
    (void)size;
    free((void *)data);
}

static uint32_t read_be32(const uint8_t *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | (uint32_t)p[3];
}

int cocoa_xwd_to_png(const char *xwd_path, const char *png_path) {
    FILE *f = fopen(xwd_path, "rb");
    if (!f) return -1;
    uint8_t hdr[100];
    if (fread(hdr, 1, sizeof(hdr), f) != sizeof(hdr)) { fclose(f); return -1; }
    uint32_t header_size = read_be32(hdr + 0);
    uint32_t version     = read_be32(hdr + 4);
    uint32_t width       = read_be32(hdr + 16);
    uint32_t height      = read_be32(hdr + 20);
    uint32_t byte_order  = read_be32(hdr + 28);
    uint32_t bpp         = read_be32(hdr + 44);
    uint32_t stride      = read_be32(hdr + 48);
    uint32_t ncolors     = read_be32(hdr + 76);
    if (version != 7 || header_size < 100 || width == 0 || height == 0 ||
        width > 16384 || height > 16384 || (bpp != 32 && bpp != 24)) {
        fclose(f);
        return -1;
    }
    uint64_t data_off = (uint64_t)header_size + (uint64_t)ncolors * 12u;
    size_t raw_bytes = (size_t)stride * (size_t)height;
    uint8_t *raw = malloc(raw_bytes);
    if (!raw) { fclose(f); return -1; }
    if (fseeko(f, (off_t)data_off, SEEK_SET) != 0 || fread(raw, 1, raw_bytes, f) != raw_bytes) {
        free(raw);
        fclose(f);
        return -1;
    }
    fclose(f);

    uint8_t *rgba = malloc((size_t)width * (size_t)height * 4u);
    if (!rgba) { free(raw); return -1; }
    for (uint32_t y = 0; y < height; ++y) {
        const uint8_t *src = raw + (size_t)y * stride;
        uint8_t *dst = rgba + (size_t)y * width * 4u;
        if (bpp == 32) {
            for (uint32_t x = 0; x < width; ++x) {
                const uint8_t *px = src + x * 4u;
                if (byte_order == 0) {
                    dst[x * 4 + 0] = px[2];
                    dst[x * 4 + 1] = px[1];
                    dst[x * 4 + 2] = px[0];
                    dst[x * 4 + 3] = 255;
                } else {
                    dst[x * 4 + 0] = px[1];
                    dst[x * 4 + 1] = px[2];
                    dst[x * 4 + 2] = px[3];
                    dst[x * 4 + 3] = 255;
                }
            }
        } else {
            for (uint32_t x = 0; x < width; ++x) {
                const uint8_t *px = src + x * 3u;
                dst[x * 4 + 0] = byte_order == 0 ? px[2] : px[0];
                dst[x * 4 + 1] = px[1];
                dst[x * 4 + 2] = byte_order == 0 ? px[0] : px[2];
                dst[x * 4 + 3] = 255;
            }
        }
    }
    free(raw);

    int ok = -1;
    @autoreleasepool {
        CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, rgba, (size_t)width * (size_t)height * 4u, free_pixel_data);
        CGImageRef img = CGImageCreate(width, height, 8, 32, (size_t)width * 4u, cs,
                                       (CGBitmapInfo)kCGBitmapByteOrderDefault | (CGBitmapInfo)kCGImageAlphaNoneSkipLast,
                                       prov, NULL, false, kCGRenderingIntentDefault);
        CGDataProviderRelease(prov);
        CGColorSpaceRelease(cs);
        if (img) {
            NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:img];
            NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
            if (png && [png writeToFile:[NSString stringWithUTF8String:png_path] atomically:YES]) ok = 0;
            CGImageRelease(img);
        } else {
            free(rgba);
        }
    }
    return ok;
}

int cocoa_clipboard_poll(int64_t *last_change_count, char *out_buf, size_t out_cap, size_t *out_len) {
    if (out_len) *out_len = 0;
    if (!last_change_count || !out_buf || !out_cap) return 0;
    int changed = 0;
    @autoreleasepool {
        NSPasteboard *pb = [NSPasteboard generalPasteboard];
        int64_t cc = (int64_t)pb.changeCount;
        if (cc != *last_change_count) {
            *last_change_count = cc;
            NSString *str = [pb stringForType:NSPasteboardTypeString];
            if (str) {
                NSData *data = [str dataUsingEncoding:NSUTF8StringEncoding];
                if (data && data.length > 0) {
                    size_t n = data.length < out_cap ? (size_t)data.length : out_cap;
                    memcpy(out_buf, data.bytes, n);
                    if (out_len) *out_len = n;
                    changed = 1;
                }
            }
        }
    }
    return changed;
}

void cocoa_clipboard_write(const char *utf8, size_t len, int64_t *last_change_count) {
    if (!utf8 || !len) return;
    @autoreleasepool {
        NSString *str = [[NSString alloc] initWithBytes:utf8 length:len encoding:NSUTF8StringEncoding];
        if (str) {
            NSPasteboard *pb = [NSPasteboard generalPasteboard];
            [pb clearContents];
            [pb setString:str forType:NSPasteboardTypeString];
            if (last_change_count) *last_change_count = (int64_t)pb.changeCount;
        }
    }
}

void cocoa_open_url(const char *url) {
    if (!url) return;
    if (strncmp(url, "http://", 7) != 0 && strncmp(url, "https://", 8) != 0) return;
    @autoreleasepool {
        NSString *str = [NSString stringWithUTF8String:url];
        NSURL *nsurl = str ? [NSURL URLWithString:str] : nil;
        if (nsurl) [[NSWorkspace sharedWorkspace] openURL:nsurl];
    }
}

int cocoa_plist_icon_file(const void *plist_bytes, size_t plist_len, char *out_name, size_t out_cap) {
    if (!plist_bytes || !plist_len || !out_name || out_cap < 2) return 0;
    out_name[0] = '\0';
    @autoreleasepool {
        NSData *data = [NSData dataWithBytesNoCopy:(void *)plist_bytes length:plist_len freeWhenDone:NO];
        id plist = [NSPropertyListSerialization propertyListWithData:data
                                                             options:NSPropertyListImmutable
                                                              format:NULL
                                                               error:nil];
        if (![plist isKindOfClass:[NSDictionary class]]) return 0;
        NSDictionary *dict = (NSDictionary *)plist;
        if ([dict[@"LSUIElement"] respondsToSelector:@selector(boolValue)] && [dict[@"LSUIElement"] boolValue])
            return 0;
        if ([dict[@"LSBackgroundOnly"] respondsToSelector:@selector(boolValue)] && [dict[@"LSBackgroundOnly"] boolValue])
            return 0;
        NSString *icon = dict[@"CFBundleIconFile"];
        if (![icon isKindOfClass:[NSString class]] || icon.length == 0)
            icon = dict[@"CFBundleIconName"];
        if (![icon isKindOfClass:[NSString class]] || icon.length == 0) return 0;
        const char *utf8 = [icon UTF8String];
        if (!utf8 || !*utf8 || strchr(utf8, '/')) return 0;
        int has_ext = strchr(utf8, '.') != NULL;
        int n = snprintf(out_name, out_cap, has_ext ? "%s" : "%s.icns", utf8);
        return (n > 0 && (size_t)n < out_cap) ? 1 : 0;
    }
}

void cocoa_set_dock_icon_data(const void *image_bytes, size_t image_len) {
    // Calling CoreDockGetProcessContext / NSApplication in the host ELFRuntimeWorker
    // opens a second host WindowServer connection (SLSMainConnectionID) for the same PID,
    // which collides with the guest's WindowServer connection and makes subsequent guest
    // SLSRegisterNotifyProc (id=30378) calls fail with kCGErrorInvalidOperation (1010 -> SIGABRT).
    (void)image_bytes;
    (void)image_len;
}
