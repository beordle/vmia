#import "display_cocoa.h"
#import "file_drop.h"
#import "file_export.h"
#include "../macos_gpu/surface_wire.h"

#import <Cocoa/Cocoa.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#import <ImageIO/ImageIO.h>
#import <QuartzCore/QuartzCore.h>
#include <inttypes.h>
#include <limits.h>
#include <math.h>
#include <pthread.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static uint64_t cocoa_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000u + (uint64_t)ts.tv_nsec / 1000u;
}

static uint32_t cocoa_now_ms(void) {
    return (uint32_t)(cocoa_now_us() / 1000u);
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

static BOOL valid_text_range(NSRange range, NSUInteger length) {
    return range.location <= length && range.length <= length - range.location;
}

static BOOL valid_text_index(NSString *text, NSUInteger index) {
    return index <= text.length && !(index && index < text.length &&
        CFStringIsSurrogateHighCharacter([text characterAtIndex:index - 1]) &&
        CFStringIsSurrogateLowCharacter([text characterAtIndex:index]));
}

static BOOL utf8_text_offset(NSString *text, NSUInteger index, uint32_t *offset) {
    if (!valid_text_index(text, index)) return NO;
    NSUInteger bytes = [[text substringToIndex:index] lengthOfBytesUsingEncoding:NSUTF8StringEncoding];
    if (bytes > HOST_TEXT_INPUT_MAX_BYTES) return NO;
    *offset = (uint32_t)bytes;
    return YES;
}

@class VmiaWindowController;
@class VmiaSurfaceView;

@interface VmiaPresentation : NSObject
@property(nonatomic, assign) CocoaDisplay *display;
@end
@implementation VmiaPresentation
@end

enum { VMIA_MAX_FRAME_SLOTS = 32, VMIA_SURFACES_PER_SLOT = 3 };

typedef struct {
    size_t count, root_index;
    HostSurfaceLayer layers[];
} VmiaSubsurfaceTree;

typedef struct {
    uint32_t win_id;
    HostWindowFrame frame;
    VmiaSubsurfaceTree *tree;
    void (*complete)(void *);
    void *read;
    uint64_t order, layout_revision, tree_revision;
} VmiaFrameJob;

typedef struct {
    uint32_t win_id;
    IOSurfaceRef surfs[VMIA_SURFACES_PER_SLOT];
    IOSurfaceRef ready, displayed;
    VmiaFrameJob *job;
    uint64_t layout_revision, tree_revision;
    int32_t pending_scale;
    NSRect pending_surface_rect;
    NSRect pending_geometry;
    HostWindowKind pending_window_kind;
    HostFrameTiming pending_timing;
    int pending_alpha;
    bool pending_native;
    int present_queued;
    VmiaSubsurfaceTree *pending_tree;
} VmiaFrameSlot;

typedef struct {
    size_t width, height;
    int has_alpha;
    uint8_t pixels[];
} VmiaFrameDump;

struct CocoaDisplay {
    mach_port_t surface_port;
    struct { uint64_t token; HostNativeSurface native; } surface_mailbox[16];
    HostDisplayCallbacks cb;
    NSMutableDictionary<NSNumber *, VmiaWindowController *> *windows;
    char dump_png_path[512];
    dispatch_queue_t dump_queue;
    VmiaFrameDump *pending_dump;
    int dump_active;
    int stopped;
    int trace_resize;
    bool trace_frames;
    HostResizeTrace resize_trace;
    int32_t scale_override;
    HostDisplayOutput *outputs;
    size_t output_count;
    uint64_t output_revision;
    NSRect primary_screen_frame;
    HostSurfaceRect controls_area;
    NSRect control_frames[3];
    __weak VmiaSurfaceView *cursor_owner;

    pthread_mutex_t frame_lock;
    dispatch_queue_t frame_queue;
    VmiaPresentation *presentation;
    uint64_t next_frame_order;
    int frame_worker_scheduled;
    VmiaFrameSlot slots[VMIA_MAX_FRAME_SLOTS];
    struct {
        uint32_t win_id;
        HostSurfaceRect rect;
    } popup_work_areas[VMIA_MAX_FRAME_SLOTS];
    __strong id deactivate_observer;
    __strong id screen_observer;

    pthread_mutex_t drag_lock;
    pthread_cond_t drag_changed;
    uint64_t next_file_drag, file_drag_id;
    uint32_t file_drag_window;
    HostFileDragStatus file_drag_status;
    int file_drop_busy, file_drop_dir;
    dispatch_queue_t file_drop_queue;
    __strong NSString *file_export_control;
    __strong VmiaFileExport *file_export;
    uint64_t file_export_id;

    pthread_mutex_t clip_lock;
    __strong VmiaFileDrop *clipboard_files;
    unsigned clipboard_file_requests;
    __strong NSDictionary<NSNumber *, NSData *> *clipboard_data;
    uint64_t clipboard_revision;
    NSInteger last_pb_change_count;
};

static CGDirectDisplayID display_id(NSScreen *screen) {
    NSNumber *number = screen.deviceDescription[@"NSScreenNumber"];
    return number.unsignedIntValue;
}

static HostSurfaceRect desktop_rect(NSRect rect, NSRect primary) {
    if (NSIsEmptyRect(rect)) return (HostSurfaceRect){0};
    CGFloat x = floor(NSMinX(rect) - NSMinX(primary));
    CGFloat y = floor(NSMaxY(primary) - NSMaxY(rect));
    return (HostSurfaceRect){(int32_t)x, (int32_t)y,
                            (int32_t)(ceil(NSMaxX(rect) - NSMinX(primary)) - x),
                            (int32_t)(ceil(NSMaxY(primary) - NSMinY(rect)) - y)};
}

static NSPasteboardType clipboard_pasteboard_type(HostClipboardFormat format) {
    switch (format) {
    case HOST_CLIPBOARD_TEXT: return NSPasteboardTypeString;
    case HOST_CLIPBOARD_HTML: return NSPasteboardTypeHTML;
    case HOST_CLIPBOARD_RTF: return NSPasteboardTypeRTF;
    case HOST_CLIPBOARD_PNG: return NSPasteboardTypePNG;
    case HOST_CLIPBOARD_TIFF: return NSPasteboardTypeTIFF;
    case HOST_CLIPBOARD_JPEG: return @"public.jpeg";
    case HOST_CLIPBOARD_FORMAT_COUNT: return nil;
    }
}

static NSData *clipboard_png_from_tiff(NSData *tiff) {
    CGImageSourceRef source = CGImageSourceCreateWithData((__bridge CFDataRef)tiff, NULL);
    if (!source) return nil;
    NSDictionary *properties = CFBridgingRelease(CGImageSourceCopyPropertiesAtIndex(source, 0, NULL));
    double width = [properties[(__bridge NSString *)kCGImagePropertyPixelWidth] doubleValue];
    double height = [properties[(__bridge NSString *)kCGImagePropertyPixelHeight] doubleValue];
    CGImageRef image = width > 0 && height > 0 && width * height <= 40000000 ?
        CGImageSourceCreateImageAtIndex(source, 0, NULL) : NULL;
    CFRelease(source);
    if (!image) return nil;
    NSMutableData *png = [NSMutableData data];
    CGImageDestinationRef destination = CGImageDestinationCreateWithData((__bridge CFMutableDataRef)png,
        CFSTR("public.png"), 1, NULL);
    BOOL written = NO;
    if (destination) {
        CGImageDestinationAddImage(destination, image, NULL);
        written = CGImageDestinationFinalize(destination);
        CFRelease(destination);
    }
    CGImageRelease(image);
    return written ? png : nil;
}

static void sync_pasteboard_from_host_main(CocoaDisplay *d, int force_notify) {
    if (!d) return;
    NSPasteboard *pb = [NSPasteboard generalPasteboard];
    NSInteger change = pb.changeCount;
    if (!force_notify && change == d->last_pb_change_count) return;

    NSMutableDictionary<NSNumber *, NSData *> *snapshot = [NSMutableDictionary dictionary];
    NSArray<NSPasteboardType> *available = pb.types;
    VmiaFileDrop *files = nil;
    if ([available containsObject:NSPasteboardTypeFileURL])
        files = [[VmiaFileDrop alloc] initWithPasteboard:pb];
    size_t total = 0;
    for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i) {
        NSPasteboardType type = clipboard_pasteboard_type((HostClipboardFormat)i);
        if (![available containsObject:type]) continue;
        NSData *bytes = i == HOST_CLIPBOARD_TEXT ? [[pb stringForType:type] dataUsingEncoding:NSUTF8StringEncoding] :
                                                  [pb dataForType:type];
        if (bytes && bytes.length <= HOST_CLIPBOARD_MAX_BYTES && bytes.length <= HOST_CLIPBOARD_TOTAL_BYTES - total) {
            snapshot[@(i)] = bytes;
            total += bytes.length;
        }
    }
    // AppKit apps can publish only TIFF while Linux browsers usually paste PNG.
    if (!snapshot[@(HOST_CLIPBOARD_PNG)] && snapshot[@(HOST_CLIPBOARD_TIFF)]) {
        NSData *png = clipboard_png_from_tiff(snapshot[@(HOST_CLIPBOARD_TIFF)]);
        if (png && png.length <= HOST_CLIPBOARD_MAX_BYTES && png.length <= HOST_CLIPBOARD_TOTAL_BYTES - total)
            snapshot[@(HOST_CLIPBOARD_PNG)] = png;
    }
    // A pasteboard owner can change during a promised-data read.
    if (pb.changeCount != change) return;
    d->last_pb_change_count = change;
    pthread_mutex_lock(&d->clip_lock);
    d->clipboard_data = [snapshot copy];
    d->clipboard_files = files;
    ++d->clipboard_revision;
    pthread_mutex_unlock(&d->clip_lock);
    if (d->cb.on_clipboard_changed) d->cb.on_clipboard_changed(d->cb.ctx);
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

static VmiaSubsurfaceTree *copy_subsurface_tree(const HostSurfaceTree *source) {
    if (!source || source->count > (SIZE_MAX - sizeof(VmiaSubsurfaceTree)) / sizeof(HostSurfaceLayer))
        return NULL;
    VmiaSubsurfaceTree *tree = malloc(sizeof(*tree) + source->count * sizeof(*tree->layers));
    if (!tree) return NULL;
    tree->count = source->count;
    tree->root_index = source->root_index;
    for (size_t i = 0; i < tree->count; ++i) {
        tree->layers[i] = source->layers[i];
        CFRetain(tree->layers[i].frame);
    }
    return tree;
}

static void release_subsurface_tree(VmiaSubsurfaceTree *tree) {
    if (!tree) return;
    for (size_t i = 0; i < tree->count; ++i) CFRelease(tree->layers[i].frame);
    free(tree);
}

static VmiaFrameJob *release_frame_slot_locked(VmiaFrameSlot *slot) {
    for (int i = 0; i < VMIA_SURFACES_PER_SLOT; ++i)
        if (slot->surfs[i]) CFRelease(slot->surfs[i]);
    if (slot->ready) CFRelease(slot->ready);
    if (slot->displayed) CFRelease(slot->displayed);
    release_subsurface_tree(slot->pending_tree);
    VmiaFrameJob *job = slot->job;
    *slot = (VmiaFrameSlot){0};
    return job;
}

static void finish_frame_job(CocoaDisplay *d, VmiaFrameJob *job, int dropped) {
    if (!job) return;
    HostFrameTiming timing = job->frame.timing;
    if (dropped && timing.commit_us && d->resize_trace.emit)
        d->resize_trace.emit(d->resize_trace.ctx, (HostResizeEvent){
            .stamp_us = cocoa_now_us(), .started_us = timing.commit_us, .window = job->win_id,
            .serial = timing.configure_serial, .stage = HOST_RESIZE_FRAME_DROP});
    release_subsurface_tree(job->tree);
    job->complete(job->read);
    free(job);
}

@interface VmiaWindow : NSWindow
@property(nonatomic) BOOL popup;
@property(nonatomic) BOOL popupGrabbed;
@property(nonatomic, weak) VmiaWindow *modalWindow;
- (BOOL)redirectToModalWindow;
@end

@implementation VmiaWindow
- (BOOL)canBecomeKeyWindow { return !self.modalWindow && (!self.popup || self.popupGrabbed); }
- (BOOL)canBecomeMainWindow { return !self.popup; }
- (BOOL)redirectToModalWindow {
    VmiaWindow *target = self.modalWindow;
    if (!target) return NO;
    while (target.modalWindow) target = target.modalWindow;
    if (target.miniaturized) [target deminiaturize:nil];
    [target makeKeyAndOrderFront:nil];
    return YES;
}
- (void)sendEvent:(NSEvent *)event {
    if (self.modalWindow) {
        switch (event.type) {
        case NSEventTypeLeftMouseDown:
        case NSEventTypeRightMouseDown:
        case NSEventTypeOtherMouseDown:
        case NSEventTypeKeyDown:
            [self redirectToModalWindow];
            return;
        case NSEventTypeLeftMouseUp:
        case NSEventTypeRightMouseUp:
        case NSEventTypeOtherMouseUp:
        case NSEventTypeMouseMoved:
        case NSEventTypeLeftMouseDragged:
        case NSEventTypeRightMouseDragged:
        case NSEventTypeOtherMouseDragged:
        case NSEventTypeMouseEntered:
        case NSEventTypeScrollWheel:
        case NSEventTypeKeyUp:
        case NSEventTypeFlagsChanged:
            return;
        default:
            break;
        }
    }
    [super sendEvent:event];
}
- (NSRect)constrainFrameRect:(NSRect)rect toScreen:(NSScreen *)screen {
    return self.popup ? rect : [super constrainFrameRect:rect toScreen:screen];
}
@end

static NSCursor *resize_cursor(uint32_t edges) {
    if (@available(macOS 15.0, *)) {
        NSUInteger position = 0;
        if (edges & DISPLAY_EDGE_TOP) position |= NSCursorFrameResizePositionTop;
        if (edges & DISPLAY_EDGE_BOTTOM) position |= NSCursorFrameResizePositionBottom;
        if (edges & DISPLAY_EDGE_LEFT) position |= NSCursorFrameResizePositionLeft;
        if (edges & DISPLAY_EDGE_RIGHT) position |= NSCursorFrameResizePositionRight;
        return [NSCursor frameResizeCursorFromPosition:(NSCursorFrameResizePosition)position
                                         inDirections:NSCursorFrameResizeDirectionsAll];
    }
    BOOL horizontal = (edges & (DISPLAY_EDGE_LEFT | DISPLAY_EDGE_RIGHT)) != 0;
    BOOL vertical = (edges & (DISPLAY_EDGE_TOP | DISPLAY_EDGE_BOTTOM)) != 0;
    if (horizontal && vertical) return NSCursor.crosshairCursor;
    return horizontal ? NSCursor.resizeLeftRightCursor : NSCursor.resizeUpDownCursor;
}

static NSEdgeInsets surface_insets(NSRect surface, NSRect geometry) {
    return NSEdgeInsetsMake(NSMinY(geometry) - NSMinY(surface), NSMinX(geometry) - NSMinX(surface),
                            NSMaxY(surface) - NSMaxY(geometry), NSMaxX(surface) - NSMaxX(geometry));
}

static NSRect frame_for_window_geometry(NSWindow *window, NSRect geometry, NSEdgeInsets insets) {
    NSRect content = NSMakeRect(geometry.origin.x - insets.left, geometry.origin.y - insets.bottom,
                                geometry.size.width + insets.left + insets.right,
                                geometry.size.height + insets.top + insets.bottom);
    return [window frameRectForContentRect:content];
}

@interface VmiaFrameView : NSView {
@public
    NSRect _surfaceRect;
}
@end

@implementation VmiaFrameView
- (nullable NSView *)hitTest:(NSPoint)point {
    (void)point;
    return nil;
}
@end

@interface VmiaSurfaceView : NSView <NSTextInputClient> {
@public
    CocoaDisplay *_display;
    uint32_t _winId;
    NSTrackingArea *_tracking;
    NSTrackingArea *_cursorTracking;
    NSCursor *_guestCursor;
    NSCursor *_edgeCursor;
    NSCursor *_appliedCursor;
    BOOL _pointerInside;
    double _pinchScale;
    VmiaFrameView *_frameView;
    NSMutableDictionary<NSNumber *, VmiaFrameView *> *_subsurfaceViews;
    NSArray<NSNumber *> *_subsurfaceOrder;
    NSUInteger _subsurfaceRootIndex;
    NSRect _subsurfaceBounds;
    BOOL _subsurfaceBoundsChanged;
    NSRect _surfaceRect;
    NSEdgeInsets _frameInsets;
    NSEdgeInsets _windowInsets;
    HostWindowSizeLimits _sizeLimits;
    BOOL _resizeInView;
    BOOL _fullscreenLayout;
    uint32_t _hoverEdges;
    uint32_t _resizeEdges;
    uint32_t _frameAnchorEdges;
    uint32_t _resizeFixedEdges;
    BOOL _guestStartedResize;
    NSPoint _resizeAnchor;
    NSRect _resizeStartGeometry;
    NSSize _resizeTargetSize;
    uint64_t _resizeReleasedAt;
    NSEventModifierFlags _lastMods;
    NSEvent *_lastMouseDown;
    NSEvent *_lastMouseDrag;
    NSString *_markedText;
    NSRange _markedSelectedRange;
    NSMutableIndexSet *_rawKeys;
    BOOL _imeHandled;
    BOOL _hadMarkedBeforeEvent;
    BOOL _interpretingKey;
    BOOL _rawKeyRequested;
    uint64_t _imeSession, _imeRevision;
    NSString *_imeSurrounding;
    NSRange _imeSelection;
    NSRect _imeCursorRect;
    VmiaFileDrop *_incomingFiles;
    uint64_t _fileDrag;
    NSInteger _fileDragSequence;
}
- (NSRect)windowGeometry;
- (CGFloat)uncoveredGeometryArea;
- (NSSize)constrainedGeometrySize:(NSSize)size;
- (void)layoutFrameView;
- (void)setGuestCursor:(NSCursor *)cursor;
- (void)clearPointerCursor;
- (void)setTextInputState:(HostTextInputState)state surrounding:(NSString *)text selection:(NSRange)selection;
- (void)applySubsurfaceTree:(const VmiaSubsurfaceTree *)tree;
- (void)beginResize:(uint32_t)edges fromEvent:(NSEvent *)event guestStarted:(BOOL)guestStarted;
- (void)cancelResize;
@end

@implementation VmiaSurfaceView

- (instancetype)initWithFrame:(NSRect)frame {
    self = [super initWithFrame:frame];
    if (self) {
        _rawKeys = [[NSMutableIndexSet alloc] init];
        _imeSelection = NSMakeRange(NSNotFound, 0);
        self.wantsLayer = YES;
        self.layer.masksToBounds = YES;
        _frameView = [[VmiaFrameView alloc] initWithFrame:NSZeroRect];
        _frameView.wantsLayer = YES;
        _frameView.layer.contentsGravity = kCAGravityResize;
        [self addSubview:_frameView];
    }
    return self;
}

- (BOOL)isFlipped { return YES; }
- (BOOL)acceptsFirstResponder { return YES; }

- (void)layoutFrameView {
    NSRect bounds = self.bounds;
    // Display each committed surface at its logical size, anchored opposite the dragged edges.
    if (!_resizeEdges && !self.window.inLiveResize && NSEqualSizes(bounds.size, _surfaceRect.size))
        _frameAnchorEdges = DISPLAY_EDGE_NONE;
    NSRect frame = {bounds.origin, _surfaceRect.size};
    frame.origin.x += _windowInsets.left - _frameInsets.left;
    frame.origin.y += _windowInsets.top - _frameInsets.top;
    if (_fullscreenLayout) {
        // Center the guest's geometry and show black around an undersized or old frame.
        frame.origin.x += (NSWidth(bounds) - NSWidth(frame) + _frameInsets.left + _frameInsets.right) / 2;
        frame.origin.y += (NSHeight(bounds) - NSHeight(frame) + _frameInsets.top + _frameInsets.bottom) / 2;
    }
    if (_frameAnchorEdges & DISPLAY_EDGE_RIGHT)
        frame.origin.x = NSMaxX(bounds) - _windowInsets.right + _frameInsets.right - NSWidth(frame);
    if (_frameAnchorEdges & DISPLAY_EDGE_BOTTOM)
        frame.origin.y = NSMaxY(bounds) - _windowInsets.bottom + _frameInsets.bottom - NSHeight(frame);
    if (!NSEqualRects(_frameView.frame, frame))
        _frameView.frame = frame;
    for (VmiaFrameView *child in _subsurfaceViews.objectEnumerator) {
        NSRect rect = NSOffsetRect(child->_surfaceRect, NSMinX(frame), NSMinY(frame));
        if (!NSEqualRects(child.frame, rect)) child.frame = rect;
    }
}

- (void)applySubsurfaceTree:(const VmiaSubsurfaceTree *)tree {
    if (!_subsurfaceViews) _subsurfaceViews = [NSMutableDictionary dictionary];
    NSMutableArray<NSNumber *> *order = [NSMutableArray arrayWithCapacity:tree->count];
    NSRect bounds = NSZeroRect;
    for (size_t i = 0; i < tree->count; ++i) {
        const HostSurfaceLayer *layer = &tree->layers[i];
        NSNumber *key = @(layer->id);
        [order addObject:key];
        VmiaFrameView *view = _subsurfaceViews[key];
        if (!view) {
            view = [[VmiaFrameView alloc] initWithFrame:NSZeroRect];
            view.wantsLayer = YES;
            view.layer.contentsGravity = kCAGravityResize;
            _subsurfaceViews[key] = view;
        }
        HostSurfaceRect r = layer->rect;
        view->_surfaceRect = NSMakeRect(r.x, r.y, r.width, r.height);
        view.layer.contentsScale = layer->scale;
        view.layer.opaque = !layer->has_alpha;
        view.layer.contents = (__bridge id)layer->frame;
        bounds = NSUnionRect(bounds, view->_surfaceRect);
    }
    if (tree->root_index != _subsurfaceRootIndex || ![_subsurfaceOrder isEqualToArray:order]) {
        NSSet<NSNumber *> *current = [NSSet setWithArray:order];
        for (NSNumber *key in _subsurfaceViews.allKeys) {
            [_subsurfaceViews[key] removeFromSuperview];
            if (![current containsObject:key]) [_subsurfaceViews removeObjectForKey:key];
        }
        for (NSUInteger i = 0; i < tree->root_index; ++i)
            [self addSubview:_subsurfaceViews[order[i]] positioned:NSWindowBelow relativeTo:_frameView];
        for (NSUInteger i = order.count; i > tree->root_index; --i)
            [self addSubview:_subsurfaceViews[order[i - 1]] positioned:NSWindowAbove relativeTo:_frameView];
        _subsurfaceOrder = [order copy];
        _subsurfaceRootIndex = tree->root_index;
    }
    _subsurfaceBoundsChanged = !NSEqualRects(_subsurfaceBounds, bounds);
    _subsurfaceBounds = bounds;
}

- (void)setFrameSize:(NSSize)size {
    [super setFrameSize:size];
    [self layoutFrameView];
}

- (void)updateTrackingAreas {
    [super updateTrackingAreas];
    if (_tracking) [self removeTrackingArea:_tracking];
    if (_cursorTracking) [self removeTrackingArea:_cursorTracking];
    _tracking = [[NSTrackingArea alloc]
        initWithRect:self.bounds
             options:(NSTrackingMouseMoved | NSTrackingMouseEnteredAndExited |
                      NSTrackingActiveAlways | NSTrackingInVisibleRect)
               owner:self
            userInfo:nil];
    [self addTrackingArea:_tracking];
    _cursorTracking = [[NSTrackingArea alloc]
        initWithRect:self.bounds options:(NSTrackingCursorUpdate | NSTrackingActiveInActiveApp | NSTrackingInVisibleRect)
        owner:self userInfo:nil];
    [self addTrackingArea:_cursorTracking];
}

- (NSPoint)surfacePointForWindowPoint:(NSPoint)windowPoint {
    NSPoint point = [self convertPoint:windowPoint fromView:nil];
    NSPoint origin = _frameView.frame.origin;
    return NSMakePoint(point.x - origin.x + _surfaceRect.origin.x,
                       point.y - origin.y + _surfaceRect.origin.y);
}

- (NSPoint)surfacePointForEvent:(NSEvent *)e {
    return [self surfacePointForWindowPoint:e.locationInWindow];
}

- (NSRect)windowGeometry {
    NSRect bounds = self.bounds;
    return NSMakeRect(bounds.origin.x + _windowInsets.left, bounds.origin.y + _windowInsets.top,
                      bounds.size.width - _windowInsets.left - _windowInsets.right,
                      bounds.size.height - _windowInsets.top - _windowInsets.bottom);
}

- (CGFloat)uncoveredGeometryArea {
    NSRect geometry = [self windowGeometry];
    NSRect overlap = NSIntersectionRect(geometry, _frameView.frame);
    return NSWidth(geometry) * NSHeight(geometry) - NSWidth(overlap) * NSHeight(overlap);
}

- (NSSize)constrainedGeometrySize:(NSSize)size {
    NSSize minimum = self.window.contentMinSize;
    CGFloat minWidth = MAX(_sizeLimits.min_width, minimum.width - _windowInsets.left - _windowInsets.right);
    CGFloat minHeight = MAX(_sizeLimits.min_height, minimum.height - _windowInsets.top - _windowInsets.bottom);
    if (_sizeLimits.max_width) size.width = MIN(size.width, _sizeLimits.max_width);
    if (_sizeLimits.max_height) size.height = MIN(size.height, _sizeLimits.max_height);
    return NSMakeSize(MAX(size.width, MAX(1, minWidth)), MAX(size.height, MAX(1, minHeight)));
}

- (uint32_t)resizeEdgesAtPoint:(NSPoint)point {
    NSRect geometry = [self windowGeometry];
    if (!_resizeInView || !NSPointInRect(point, geometry)) return DISPLAY_EDGE_NONE;
    const CGFloat grip = 5.0;
    uint32_t edges = DISPLAY_EDGE_NONE;
    if (point.x - NSMinX(geometry) < grip) edges |= DISPLAY_EDGE_LEFT;
    else if (NSMaxX(geometry) - point.x <= grip) edges |= DISPLAY_EDGE_RIGHT;
    if (point.y - NSMinY(geometry) < grip) edges |= DISPLAY_EDGE_TOP;
    else if (NSMaxY(geometry) - point.y <= grip) edges |= DISPLAY_EDGE_BOTTOM;
    return edges;
}

- (void)clearPointerCursor {
    if (_display && _display->cursor_owner == self) {
        if (_appliedCursor && NSCursor.currentCursor == _appliedCursor) [NSCursor.arrowCursor set];
        _display->cursor_owner = nil;
    }
    _appliedCursor = nil;
}

- (void)refreshPointerCursor {
    VmiaWindow *window = (VmiaWindow *)self.window;
    if (!_display || (!_pointerInside && !_resizeEdges) || !window.visible || window.modalWindow) {
        [self clearPointerCursor];
        return;
    }
    NSCursor *cursor = _edgeCursor ?: _guestCursor ?: NSCursor.arrowCursor;
    if (_display->cursor_owner == self && _appliedCursor == cursor && NSCursor.currentCursor == cursor) return;
    [cursor set];
    _appliedCursor = cursor;
    _display->cursor_owner = self;
}

- (void)setGuestCursor:(NSCursor *)cursor {
    _guestCursor = cursor;
    [self refreshPointerCursor];
}

- (void)updateResizeCursor:(uint32_t)edges {
    if (_hoverEdges != edges) {
        _hoverEdges = edges;
        _edgeCursor = edges ? resize_cursor(edges) : nil;
    }
    [self refreshPointerCursor];
}

- (BOOL)ownsCursorAtPoint:(NSPoint)point {
    return NSPointInRect(point, self.visibleRect) &&
        [self hitTest:[self convertPoint:point toView:self.superview]] == self;
}

- (void)cursorUpdate:(NSEvent *)event {
    NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    _pointerInside = [self ownsCursorAtPoint:point];
    if (!NSEvent.pressedMouseButtons) [self updateResizeCursor:_pointerInside ? [self resizeEdgesAtPoint:point] : 0];
    else [self refreshPointerCursor];
}

- (void)beginResize:(uint32_t)edges fromEvent:(NSEvent *)event guestStarted:(BOOL)guestStarted {
    if (!edges || _resizeEdges || !event) return;
    NSPoint point = [self convertPoint:event.locationInWindow fromView:nil];
    if (_resizeInView && !NSPointInRect(point, [self windowGeometry])) return;
    _resizeEdges = edges;
    _resizeReleasedAt = 0;
    _frameAnchorEdges = DISPLAY_EDGE_NONE;
    if (edges & DISPLAY_EDGE_LEFT) _frameAnchorEdges |= DISPLAY_EDGE_RIGHT;
    if (edges & DISPLAY_EDGE_TOP) _frameAnchorEdges |= DISPLAY_EDGE_BOTTOM;
    _resizeFixedEdges = _frameAnchorEdges;
    _guestStartedResize = guestStarted;
    _resizeAnchor = [self.window convertPointToScreen:event.locationInWindow];
    _resizeStartGeometry = [self.window convertRectToScreen:[self convertRect:[self windowGeometry] toView:nil]];
    _resizeTargetSize = _resizeStartGeometry.size;
    [self updateResizeCursor:edges];
    if (!guestStarted && _display && _display->cb.on_pointer_leave)
        _display->cb.on_pointer_leave(_display->cb.ctx, _winId);
}

- (void)cancelResize {
    _resizeEdges = DISPLAY_EDGE_NONE;
    _resizeReleasedAt = 0;
}

- (void)updateResizeTarget:(NSEvent *)event live:(BOOL)live {
    NSWindow *window = self.window;
    NSPoint point = [window convertPointToScreen:event.locationInWindow];
    CGFloat dx = point.x - _resizeAnchor.x, dy = point.y - _resizeAnchor.y;
    NSSize size = _resizeStartGeometry.size;
    if (_resizeEdges & DISPLAY_EDGE_LEFT) {
        size.width -= dx;
    } else if (_resizeEdges & DISPLAY_EDGE_RIGHT) {
        size.width += dx;
    }
    if (_resizeEdges & DISPLAY_EDGE_BOTTOM) {
        size.height -= dy;
    } else if (_resizeEdges & DISPLAY_EDGE_TOP) {
        size.height += dy;
    }
    size = [self constrainedGeometrySize:size];
    size = NSMakeSize(floor(size.width), floor(size.height));

    if (!NSEqualSizes(size, _resizeTargetSize)) {
        uint64_t started_us = _display && _display->trace_resize ? cocoa_now_us() : 0;
        _resizeTargetSize = size;
        if (live && _display && _display->cb.on_configure)
            _display->cb.on_configure(_display->cb.ctx, _winId, (int32_t)size.width,
                                      (int32_t)size.height, 0, 1);
        if (started_us)
            fprintf(stderr, "resize_trace stage=drag window=%u started_us=%" PRIu64
                            " stamp_us=%" PRIu64 " uncovered_pt2=%.0f target_w=%.0f target_h=%.0f\n",
                    _winId, started_us, cocoa_now_us(), [self uncoveredGeometryArea],
                    size.width, size.height);
    }
}

- (void)mouseMoved:(NSEvent *)e {
    // AppKit sends tracking events as the view moves under the grabbed pointer.
    // They are not guest hover changes while the host owns the resize gesture.
    if (_resizeEdges || self.window.inLiveResize) return;
    NSPoint point = [self convertPoint:e.locationInWindow fromView:nil];
    _pointerInside = [self ownsCursorAtPoint:point];
    if (!NSEvent.pressedMouseButtons) {
        [self updateResizeCursor:_pointerInside ? [self resizeEdgesAtPoint:point] : DISPLAY_EDGE_NONE];
    } else [self refreshPointerCursor];
    if (_display && _display->cb.on_pointer_motion) {
        NSPoint p = [self surfacePointForEvent:e];
        _display->cb.on_pointer_motion(_display->cb.ctx, _winId, p.x, p.y, cocoa_now_ms());
    }
}

- (void)mouseDragged:(NSEvent *)e {
    if (_resizeEdges) [self updateResizeTarget:e live:YES];
    else {
        _lastMouseDrag = e;
        [self mouseMoved:e];
    }
}
- (void)rightMouseDragged:(NSEvent *)e { [self mouseMoved:e]; }
- (void)otherMouseDragged:(NSEvent *)e { [self mouseMoved:e]; }

- (void)mouseEntered:(NSEvent *)e { [self mouseMoved:e]; }

- (void)mouseExited:(NSEvent *)e {
    (void)e;
    _pointerInside = NO;
    if (_resizeEdges || self.window.inLiveResize) return;
    if (!NSEvent.pressedMouseButtons) _guestCursor = nil;
    [self updateResizeCursor:DISPLAY_EDGE_NONE];
    if (_display && _display->cb.on_pointer_leave)
        _display->cb.on_pointer_leave(_display->cb.ctx, _winId);
}

- (void)sendFileDragPhase:(HostFileDragPhase)phase info:(nullable id<NSDraggingInfo>)sender {
    CocoaDisplay *display = _display;
    if (!display || !display->cb.on_file_drag || !_fileDrag) return;
    NSPoint point = NSMakePoint(-1e6, -1e6);
    if (sender) {
        NSPoint location = sender.draggingLocation;
        if ([self ownsCursorAtPoint:[self convertPoint:location fromView:nil]])
            point = [self surfacePointForWindowPoint:location];
    }
    display->cb.on_file_drag(display->cb.ctx, _winId, (HostFileDragEvent){
        .id = _fileDrag, .phase = phase, .x = point.x, .y = point.y, .time_ms = cocoa_now_ms(),
        .uri_list = phase == HOST_FILE_DRAG_ENTER ? _incomingFiles.uriList.UTF8String : NULL,
    });
}

- (NSDragOperation)fileDragOperation {
    CocoaDisplay *display = _display;
    if (!display || !_fileDrag) return NSDragOperationNone;
    pthread_mutex_lock(&display->drag_lock);
    BOOL copy = display->file_drag_id == _fileDrag &&
        (display->file_drag_status == HOST_FILE_DRAG_PENDING || display->file_drag_status == HOST_FILE_DRAG_COPY);
    pthread_mutex_unlock(&display->drag_lock);
    return copy ? NSDragOperationCopy : NSDragOperationNone;
}

- (void)cancelIncomingFileDrag {
    if (!_fileDrag) return;
    [self sendFileDragPhase:HOST_FILE_DRAG_LEAVE info:nil];
    CocoaDisplay *display = _display;
    if (display) {
        pthread_mutex_lock(&display->drag_lock);
        if (display->file_drag_id == _fileDrag) display->file_drag_id = 0;
        pthread_mutex_unlock(&display->drag_lock);
    }
    _fileDrag = 0;
    _incomingFiles = nil;
}

- (NSDragOperation)draggingEntered:(id<NSDraggingInfo>)sender {
    [self cancelIncomingFileDrag];
    CocoaDisplay *display = _display;
    if (!display || display->file_drop_dir < 0 || !display->cb.on_file_drag ||
        ((VmiaWindow *)self.window).modalWindow || !(sender.draggingSourceOperationMask & NSDragOperationCopy))
        return NSDragOperationNone;

    pthread_mutex_lock(&display->drag_lock);
    BOOL busy = display->file_drop_busy;
    pthread_mutex_unlock(&display->drag_lock);
    if (busy) return NSDragOperationNone;

    _incomingFiles = [[VmiaFileDrop alloc] initWithPasteboard:sender.draggingPasteboard];
    if (!_incomingFiles) return NSDragOperationNone;
    _fileDragSequence = sender.draggingSequenceNumber;
    _fileDrag = ++display->next_file_drag;
    pthread_mutex_lock(&display->drag_lock);
    display->file_drag_id = _fileDrag;
    display->file_drag_window = _winId;
    display->file_drag_status = HOST_FILE_DRAG_PENDING;
    pthread_mutex_unlock(&display->drag_lock);
    [self sendFileDragPhase:HOST_FILE_DRAG_ENTER info:sender];
    return [self fileDragOperation];
}

- (NSDragOperation)draggingUpdated:(id<NSDraggingInfo>)sender {
    if (!_fileDrag || sender.draggingSequenceNumber != _fileDragSequence) return NSDragOperationNone;
    [self sendFileDragPhase:HOST_FILE_DRAG_MOTION info:sender];
    return [self fileDragOperation];
}

- (BOOL)wantsPeriodicDraggingUpdates { return YES; }

- (void)draggingExited:(nullable id<NSDraggingInfo>)sender {
    if (!sender || sender.draggingSequenceNumber == _fileDragSequence) [self cancelIncomingFileDrag];
}

- (void)draggingEnded:(id<NSDraggingInfo>)sender {
    if (sender.draggingSequenceNumber == _fileDragSequence) [self cancelIncomingFileDrag];
}

- (BOOL)prepareForDragOperation:(id<NSDraggingInfo>)sender {
    return sender.draggingSequenceNumber == _fileDragSequence && [self fileDragOperation] == NSDragOperationCopy;
}

- (BOOL)performDragOperation:(id<NSDraggingInfo>)sender {
    CocoaDisplay *display = _display;
    if (!display || !_fileDrag || sender.draggingSequenceNumber != _fileDragSequence) return NO;

    pthread_mutex_lock(&display->drag_lock);
    BOOL copying = display->file_drag_id == _fileDrag && display->file_drag_status == HOST_FILE_DRAG_COPY;
    pthread_mutex_unlock(&display->drag_lock);
    if (!copying) {
        [self cancelIncomingFileDrag];
        return NO;
    }

    [self sendFileDragPhase:HOST_FILE_DRAG_DROP info:sender];
    pthread_mutex_lock(&display->drag_lock);
    // The compositor rechecks the actual destination before approving the copy.
    struct timespec deadline;
    clock_gettime(CLOCK_REALTIME, &deadline);
    deadline.tv_nsec += 80000000;
    if (deadline.tv_nsec >= 1000000000) {
        ++deadline.tv_sec;
        deadline.tv_nsec -= 1000000000;
    }
    while (display->file_drag_id == _fileDrag && display->file_drag_status == HOST_FILE_DRAG_COPY) {
        if (pthread_cond_timedwait(&display->drag_changed, &display->drag_lock, &deadline) != 0) break;
    }
    BOOL approved = display->file_drag_id == _fileDrag && display->file_drag_status == HOST_FILE_DRAG_STAGING;
    if (approved) {
        display->file_drop_busy = 1;
        display->file_drag_id = 0;
    }
    pthread_mutex_unlock(&display->drag_lock);
    if (!approved) {
        [self cancelIncomingFileDrag];
        return NO;
    }

    VmiaFileDrop *files = _incomingFiles;
    uint64_t id = _fileDrag;
    uint32_t window = _winId;
    _incomingFiles = nil;
    _fileDrag = 0;
    dispatch_async(display->file_drop_queue, ^{
        @autoreleasepool {
            BOOL ready = [files copyIntoDirectory:display->file_drop_dir];
            display->cb.on_file_drag(display->cb.ctx, window, (HostFileDragEvent){
                .id = id, .phase = ready ? HOST_FILE_DRAG_READY : HOST_FILE_DRAG_FAILED,
            });
        }
        pthread_mutex_lock(&display->drag_lock);
        display->file_drop_busy = 0;
        pthread_mutex_unlock(&display->drag_lock);
    });
    return YES;
}

- (void)sendButton:(uint32_t)btn pressed:(uint32_t)pressed event:(NSEvent *)e {
    [self mouseMoved:e];
    if (_display && _display->cb.on_pointer_button)
        _display->cb.on_pointer_button(_display->cb.ctx, _winId, btn, pressed, cocoa_now_ms());
}

- (void)mouseDown:(NSEvent *)e {
    _lastMouseDrag = nil;
    [self.window makeFirstResponder:self];
    NSPoint point = [self convertPoint:e.locationInWindow fromView:nil];
    uint32_t edges = [self resizeEdgesAtPoint:point];
    if (edges) {
        [self beginResize:edges fromEvent:e guestStarted:NO];
        return;
    }
    _lastMouseDown = e;
    if (_display) sync_pasteboard_from_host_main(_display, 0);
    [self sendButton:DISPLAY_BTN_LEFT pressed:1 event:e];
}
- (void)mouseUp:(NSEvent *)e {
    _lastMouseDown = nil;
    _lastMouseDrag = nil;
    if (!_resizeEdges) {
        [self sendButton:DISPLAY_BTN_LEFT pressed:0 event:e];
        return;
    }
    [self updateResizeTarget:e live:NO];
    _resizeEdges = DISPLAY_EDGE_NONE;
    NSSize size = _resizeTargetSize;
    _resizeReleasedAt = cocoa_now_us();
    if (_display && _display->cb.on_configure) {
        _display->cb.on_configure(_display->cb.ctx, _winId, (int32_t)size.width,
                                  (int32_t)size.height, 0, 0);
    }
    [self layoutFrameView];
    if (_guestStartedResize) [self sendButton:DISPLAY_BTN_LEFT pressed:0 event:e];
    else [self mouseMoved:e];
}
- (void)rightMouseDown:(NSEvent *)e {
    if (_display) sync_pasteboard_from_host_main(_display, 0);
    [self sendButton:DISPLAY_BTN_RIGHT  pressed:1 event:e];
}
- (void)rightMouseUp:(NSEvent *)e   { [self sendButton:DISPLAY_BTN_RIGHT  pressed:0 event:e]; }
- (void)otherMouseDown:(NSEvent *)e { [self sendButton:DISPLAY_BTN_MIDDLE pressed:1 event:e]; }
- (void)otherMouseUp:(NSEvent *)e   { [self sendButton:DISPLAY_BTN_MIDDLE pressed:0 event:e]; }

- (void)scrollWheel:(NSEvent *)e {
    if (!_display || !_display->cb.on_pointer_axis) return;
    [self mouseMoved:e];
    uint32_t t = cocoa_now_ms();
    double mul = e.hasPreciseScrollingDeltas ? 1.0 : 12.0;
    if (e.scrollingDeltaY != 0.0)
        _display->cb.on_pointer_axis(_display->cb.ctx, _winId, DISPLAY_AXIS_VERTICAL, -e.scrollingDeltaY * mul, t);
    if (e.scrollingDeltaX != 0.0)
        _display->cb.on_pointer_axis(_display->cb.ctx, _winId, DISPLAY_AXIS_HORIZONTAL, -e.scrollingDeltaX * mul, t);
}

- (void)finishPinch:(HostPinchPhase)phase time:(uint32_t)time {
    if (!_pinchScale) return;
    _pinchScale = 0;
    if (_display && _display->cb.on_pointer_pinch)
        _display->cb.on_pointer_pinch(_display->cb.ctx, _winId, phase, 1.0, time);
}

- (void)endGestureWithEvent:(NSEvent *)e {
    [self finishPinch:e.phase & NSEventPhaseCancelled ? HOST_PINCH_CANCEL : HOST_PINCH_END time:cocoa_now_ms()];
    [super endGestureWithEvent:e];
}

- (void)magnifyWithEvent:(NSEvent *)e {
    if (!_display || !_display->cb.on_pointer_pinch) return;
    uint32_t time = cocoa_now_ms();
    NSEventPhase phase = e.phase;
    if ((phase & NSEventPhaseCancelled) || _resizeEdges || self.window.inLiveResize) {
        [self finishPinch:HOST_PINCH_CANCEL time:time];
        return;
    }
    if (phase & NSEventPhaseBegan) [self finishPinch:HOST_PINCH_CANCEL time:time];
    double delta = e.magnification;
    if (!_pinchScale && !(phase & (NSEventPhaseMayBegin | NSEventPhaseEnded)) &&
        ((phase & NSEventPhaseBegan) || (isfinite(delta) && delta != 0))) {
        [self mouseMoved:e];
        _pinchScale = 1.0;
        _display->cb.on_pointer_pinch(_display->cb.ctx, _winId, HOST_PINCH_BEGIN, _pinchScale, time);
    }
    double scale = _pinchScale + delta;
    if (_pinchScale && delta != 0 && isfinite(scale) && scale > 0) {
        _pinchScale = scale;
        _display->cb.on_pointer_pinch(_display->cb.ctx, _winId, HOST_PINCH_UPDATE, scale, time);
    }
    if (phase & NSEventPhaseEnded) [self finishPinch:HOST_PINCH_END time:time];
}

- (void)sendRawKey:(NSEvent *)e pressed:(uint32_t)pressed {
    if (!_display || !_display->cb.on_key) return;
    uint32_t lkc = mac_keycode_to_linux(e.keyCode);
    if (!lkc) return;
    int map_cmd = ((e.modifierFlags & NSEventModifierFlagCommand) &&
                   !(e.modifierFlags & NSEventModifierFlagControl) &&
                   mac_cmd_maps_to_ctrl(e.keyCode)) ? 1 : 0;
    if (pressed && e.keyCode == 0x09 &&
        (e.modifierFlags & (NSEventModifierFlagCommand | NSEventModifierFlagControl))) {
        // Publish the native selection before the guest handles the shortcut.
        sync_pasteboard_from_host_main(_display, 0);
    }
    uint32_t locked = 0;
    uint32_t dep = mac_mods_to_xkb(e.modifierFlags, &locked, map_cmd);
    _display->cb.on_key(_display->cb.ctx, _winId, lkc, pressed, dep, 0, locked, cocoa_now_ms());
}

- (void)keyDown:(NSEvent *)e {
    BOOL command = (e.modifierFlags & NSEventModifierFlagCommand) != 0;
    if (command && e.keyCode == 0x0C) { // Cmd+Q
        if (_display && _display->cb.on_close)
            _display->cb.on_close(_display->cb.ctx, _winId);
        return;
    }
    if (command && !(e.modifierFlags & NSEventModifierFlagControl) && mac_cmd_maps_to_ctrl(e.keyCode)) {
        // AppKit can consume the release of a Command key equivalent. Deliver
        // the translated shortcut as a pair so Wayland never repeats it.
        if (!e.isARepeat) {
            [self sendRawKey:e pressed:1];
            [self sendRawKey:e pressed:0];
        }
        return;
    }
    BOOL hasShortcutMod = (e.modifierFlags & (NSEventModifierFlagControl | NSEventModifierFlagCommand)) != 0;
    _hadMarkedBeforeEvent = (_markedText.length > 0);
    if (!_imeSession || (!_hadMarkedBeforeEvent && (hasShortcutMod || is_non_text_keycode(e.keyCode)))) {
        [_rawKeys addIndex:e.keyCode];
        [self sendRawKey:e pressed:1];
        return;
    }
    _imeHandled = NO;
    _rawKeyRequested = NO;
    _interpretingKey = YES;
    BOOL handled = [self.inputContext handleEvent:e];
    _interpretingKey = NO;
    _hadMarkedBeforeEvent = NO;
    if (!_imeHandled && (!_imeSession || !handled || _rawKeyRequested)) {
        [_rawKeys addIndex:e.keyCode];
        [self sendRawKey:e pressed:1];
    }
}

- (void)keyUp:(NSEvent *)e {
    if (![_rawKeys containsIndex:e.keyCode]) return;
    [_rawKeys removeIndex:e.keyCode];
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

- (void)setTextInputState:(HostTextInputState)state surrounding:(NSString *)text selection:(NSRange)selection {
    NSRect caret = NSMakeRect(state.caret.x, state.caret.y, state.caret.width, state.caret.height);
    BOOL switched = _imeSession != state.session;
    BOOL moved = !NSEqualRects(_imeCursorRect, caret);
    if (switched) {
        _imeSession = 0;
        _markedText = nil;
        [self.inputContext discardMarkedText];
    }
    _imeSession = state.session;
    _imeRevision = text ? state.surrounding_revision : 0;
    _imeSurrounding = text;
    _imeSelection = selection;
    _imeCursorRect = caret;
    if (switched || moved) [self.inputContext invalidateCharacterCoordinates];
}

- (void)sendTextEdit:(HostTextEdit)edit {
    if (!_imeSession || !_display || !_display->cb.on_ime_edit) return;
    edit.session = _imeSession;
    _display->cb.on_ime_edit(_display->cb.ctx, _winId, edit);
    _imeHandled = YES;
}

- (void)cancelMarkedText {
    if (!_markedText.length) return;
    _markedText = nil;
    [self sendTextEdit:(HostTextEdit){0}];
}

- (BOOL)prepareReplacement:(NSRange)range text:(NSString **)text edit:(HostTextEdit *)edit {
    NSRange marked = [self markedRange];
    if (marked.location != NSNotFound) {
        if (range.location >= marked.location &&
            valid_text_range(NSMakeRange(range.location - marked.location, range.length), marked.length)) {
            NSRange relative = NSMakeRange(range.location - marked.location, range.length);
            uint32_t start, end;
            if (!utf8_text_offset(_markedText, relative.location, &start) ||
                !utf8_text_offset(_markedText, NSMaxRange(relative), &end)) return NO;
            *text = [_markedText stringByReplacingCharactersInRange:relative withString:*text];
            return YES;
        }
        if (range.length > NSUIntegerMax - range.location || range.location > marked.location ||
            NSMaxRange(range) < NSMaxRange(marked) || !_imeSurrounding) return NO;
        NSUInteger tail = NSMaxRange(range) - NSMaxRange(marked);
        if (tail > _imeSurrounding.length - NSMaxRange(_imeSelection)) return NO;
        range.length = NSMaxRange(_imeSelection) + tail - range.location;
    }
    if (!_imeSurrounding || !valid_text_range(range, _imeSurrounding.length) ||
        range.location > _imeSelection.location || NSMaxRange(range) < NSMaxRange(_imeSelection)) return NO;
    uint32_t start, end, first, last;
    if (!utf8_text_offset(_imeSurrounding, range.location, &start) ||
        !utf8_text_offset(_imeSurrounding, NSMaxRange(range), &end) ||
        !utf8_text_offset(_imeSurrounding, _imeSelection.location, &first) ||
        !utf8_text_offset(_imeSurrounding, NSMaxRange(_imeSelection), &last)) return NO;
    edit->surrounding_revision = _imeRevision;
    edit->delete_before = first - start;
    edit->delete_after = end - last;
    return YES;
}

- (void)insertText:(id)aString replacementRange:(NSRange)replacementRange {
    if (!_imeSession) return;
    NSString *text = [aString isKindOfClass:NSAttributedString.class] ? [aString string] : aString;
    BOOL explicitRange = replacementRange.location != NSNotFound;
    BOOL wasMarked = _markedText.length || _hadMarkedBeforeEvent;
    // Leave ordinary typing on the raw-key path so it also works with Linux non-IME widgets.
    if (!explicitRange && !wasMarked && _interpretingKey && !string_needs_ime_commit(text)) {
        _rawKeyRequested = YES;
        return;
    }
    _imeHandled = YES;
    text = text ?: @"";
    HostTextEdit edit = {.commit = 1};
    if (explicitRange && ![self prepareReplacement:replacementRange text:&text edit:&edit]) return;
    uint32_t size;
    if (!utf8_text_offset(text, text.length, &size) || !(edit.text = text.UTF8String) || strlen(edit.text) != size) return;
    _markedText = nil;
    [self sendTextEdit:edit];
}

- (void)setMarkedText:(id)aString selectedRange:(NSRange)selectedRange replacementRange:(NSRange)replacementRange {
    if (!_imeSession) return;
    NSString *text = [aString isKindOfClass:NSAttributedString.class] ? [aString string] : aString;
    text = text ?: @"";
    NSUInteger offset = 0;
    _imeHandled = YES;
    if (_markedText.length && replacementRange.location != NSNotFound) {
        uint32_t start, end;
        if (!valid_text_range(replacementRange, _markedText.length) ||
            !utf8_text_offset(_markedText, replacementRange.location, &start) ||
            !utf8_text_offset(_markedText, NSMaxRange(replacementRange), &end)) return;
        offset = replacementRange.location;
    }
    if (selectedRange.location != NSNotFound && !valid_text_range(selectedRange, text.length)) return;
    if (_markedText.length && replacementRange.location != NSNotFound)
        text = [_markedText stringByReplacingCharactersInRange:replacementRange withString:text];
    if (!text.length) {
        [self cancelMarkedText];
        return;
    }
    uint32_t size;
    const char *utf8 = text.UTF8String;
    if (!utf8_text_offset(text, text.length, &size) || !utf8 || strlen(utf8) != size) return;
    HostTextEdit edit = {.text = utf8, .cursor_begin = -1, .cursor_end = -1};
    if (selectedRange.location != NSNotFound) {
        selectedRange.location += offset;
        uint32_t first, last;
        if (!utf8_text_offset(text, selectedRange.location, &first) ||
            !utf8_text_offset(text, NSMaxRange(selectedRange), &last)) return;
        edit.cursor_begin = (int32_t)first;
        edit.cursor_end = (int32_t)last;
    }
    _markedText = [text copy];
    _markedSelectedRange = selectedRange;
    [self sendTextEdit:edit];
}

- (void)unmarkText {
    if (_markedText.length) [self insertText:_markedText replacementRange:NSMakeRange(NSNotFound, 0)];
}

- (void)doCommandBySelector:(SEL)selector {
    if (selector == @selector(cancelOperation:)) [self cancelMarkedText];
    if (_markedText.length) _imeHandled = YES;
    else _rawKeyRequested = YES;
}

- (NSRange)selectedRange {
    if (!_markedText.length || _markedSelectedRange.location == NSNotFound)
        return _markedText.length ? NSMakeRange(NSNotFound, 0) : _imeSelection;
    NSRange selected = _markedSelectedRange;
    selected.location += [self markedRange].location;
    return selected;
}

- (NSRange)markedRange {
    if (!_markedText.length) return NSMakeRange(NSNotFound, 0);
    return NSMakeRange(_imeSurrounding ? _imeSelection.location : 0, _markedText.length);
}

- (BOOL)hasMarkedText {
    return _markedText.length > 0;
}

- (nullable NSAttributedString *)attributedSubstringForProposedRange:(NSRange)range
                                                        actualRange:(nullable NSRangePointer)actualRange {
    if (actualRange) *actualRange = NSMakeRange(NSNotFound, 0);
    NSString *text = _imeSurrounding;
    if (_markedText.length) {
        text = text ? [text stringByReplacingCharactersInRange:_imeSelection withString:_markedText] : _markedText;
    }
    if (!text || range.location > text.length) return nil;
    range.length = MIN(range.length, text.length - range.location);
    if (!valid_text_index(text, range.location) || !valid_text_index(text, NSMaxRange(range))) return nil;
    if (actualRange) *actualRange = range;
    return [[NSAttributedString alloc] initWithString:[text substringWithRange:range]];
}

- (NSArray<NSAttributedStringKey> *)validAttributesForMarkedText {
    return @[];
}

- (NSRect)firstRectForCharacterRange:(NSRange)range actualRange:(nullable NSRangePointer)actualRange {
    (void)range;
    NSRange selection = [self selectedRange];
    if (actualRange) *actualRange = NSMakeRange(selection.location, 0);
    if (!_imeSession || !self.window) return NSZeroRect;
    NSRect rect = _imeCursorRect;
    if (rect.size.height > 0) {
        NSPoint origin = _frameView.frame.origin;
        rect = NSOffsetRect(rect, origin.x - _surfaceRect.origin.x, origin.y - _surfaceRect.origin.y);
        rect.size.width = MAX(1, rect.size.width);
    } else {
        NSRect geometry = [self windowGeometry];
        rect = NSMakeRect(NSMinX(geometry), NSMinY(geometry), 1, 1);
    }
    return [self.window convertRectToScreen:[self convertRect:rect toView:nil]];
}

- (NSUInteger)characterIndexForPoint:(NSPoint)point {
    NSRect caret = [self firstRectForCharacterRange:NSMakeRange(NSNotFound, 0) actualRange:NULL];
    return NSPointInRect(point, caret) ? [self selectedRange].location : NSNotFound;
}

@end

static NSWindowStyleMask window_style(HostWindowKind kind) {
    switch (kind) {
    case HOST_WINDOW_TITLED:
        return NSWindowStyleMaskTitled | NSWindowStyleMaskClosable |
               NSWindowStyleMaskMiniaturizable | NSWindowStyleMaskResizable;
    case HOST_WINDOW_CLIENT_DECORATED:
    case HOST_WINDOW_CLIENT_DECORATED_WITH_CONTROLS:
        return NSWindowStyleMaskBorderless | NSWindowStyleMaskMiniaturizable;
    case HOST_WINDOW_POPUP:
        return NSWindowStyleMaskBorderless;
    }
    return NSWindowStyleMaskBorderless;
}

static BOOL is_client_decorated(HostWindowKind kind) {
    return kind == HOST_WINDOW_CLIENT_DECORATED || kind == HOST_WINDOW_CLIENT_DECORATED_WITH_CONTROLS;
}

static const NSWindowButton window_control_kinds[] = {
    NSWindowCloseButton, NSWindowMiniaturizeButton, NSWindowZoomButton,
};

static void measure_window_controls(CocoaDisplay *display) {
    NSWindowStyleMask style = window_style(HOST_WINDOW_TITLED) | NSWindowStyleMaskFullSizeContentView;
    NSWindow *reference = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 600, 400)
                                                    styleMask:style backing:NSBackingStoreBuffered defer:NO];
    reference.releasedWhenClosed = NO;
    reference.titleVisibility = NSWindowTitleHidden;
    reference.titlebarAppearsTransparent = YES;
    NSView *content = reference.contentView;
    [content layoutSubtreeIfNeeded];
    NSRect bounds = content.bounds;
    NSRect occupied = NSZeroRect;
    for (size_t i = 0; i < sizeof(window_control_kinds) / sizeof(window_control_kinds[0]); ++i) {
        NSButton *button = [reference standardWindowButton:window_control_kinds[i]];
        if (!button) return;
        NSRect frame = [content convertRect:button.bounds fromView:button];
        frame.origin.x -= NSMinX(bounds);
        frame.origin.y = NSMaxY(bounds) - NSMaxY(frame);
        display->control_frames[i] = frame;
        occupied = NSUnionRect(occupied, frame);
    }
    CGFloat width = NSMaxX(occupied) + NSMinX(occupied);
    CGFloat height = MAX(NSMaxY(occupied), NSHeight(bounds) - NSHeight(reference.contentLayoutRect));
    if (width > 0 && height > 0)
        display->controls_area = (HostSurfaceRect){.width = (int32_t)ceil(width), .height = (int32_t)ceil(height)};
}

static void set_window_kind(NSWindow *window, HostWindowKind kind) {
    window.styleMask = window_style(kind);
    BOOL titled = kind == HOST_WINDOW_TITLED;
    window.opaque = titled;
    window.backgroundColor = titled ? NSColor.windowBackgroundColor : NSColor.clearColor;
    window.hasShadow = titled;
}

@interface VmiaWindowController : NSObject <NSWindowDelegate> {
@public
    CocoaDisplay *_display;
    uint32_t _winId;
    VmiaWindow *_window;
    VmiaSurfaceView *_view;
    HostWindowKind _kind;
    BOOL _maximized;
    BOOL _applyingLayout;
    BOOL _clientClose;
    BOOL _modal;
    BOOL _fullscreen;
    BOOL _fullscreenTransition;
    int _queuedFullscreen;
    uint32_t _queuedFullscreenDisplay;
    BOOL _hasDeferredRelation;
    HostWindowRelation _deferredRelation;
    NSRect _windowedGeometry;
    NSEdgeInsets _windowedInsets;
    NSRect _savedFrame;
    NSRect _geometryRect;
    NSRect _nativeResizeStartFrame;
    NSArray<NSButton *> *_nativeControls;
    __weak VmiaWindowController *_popupParent;
    NSPoint _popupOffset;
    HostSurfaceRect _popupWorkArea;
    HostWindowLocation _lastLocation;
}
- (NSRect)geometryOnScreen;
- (void)setGeometryOnScreen:(NSRect)geometry;
- (void)setSizeLimits:(HostWindowSizeLimits)limits;
- (void)applySurface:(NSRect)surface geometry:(NSRect)geometry kind:(HostWindowKind)kind timing:(HostFrameTiming)timing;
- (void)updateNativeControls;
- (void)setMaximized:(BOOL)maximized;
- (void)setFullscreen:(BOOL)fullscreen onDisplay:(uint32_t)output;
- (void)updatePopupWorkArea;
- (void)updatePopupPlacement;
- (void)updateOutputLocation;
@end

static void refresh_modal_windows(CocoaDisplay *d);
static void attach_toplevel(CocoaDisplay *d, VmiaWindowController *ctrl, HostWindowRelation relation,
                            BOOL center_on_parent);
static void refresh_native_outputs(CocoaDisplay *display);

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
    [_view->_rawKeys removeAllIndexes];
    [_view setTextInputState:(HostTextInputState){0} surrounding:nil selection:NSMakeRange(NSNotFound, 0)];
    if (_display && _display->cb.on_focus)
        _display->cb.on_focus(_display->cb.ctx, _winId, 0);
}

- (NSRect)geometryOnScreen {
    return [_window convertRectToScreen:[_view convertRect:[_view windowGeometry] toView:nil]];
}

- (void)setGeometryOnScreen:(NSRect)geometry {
    [_window setFrame:frame_for_window_geometry(_window, geometry, _view->_windowInsets) display:YES animate:NO];
}

- (void)updateOutputLocation {
    CocoaDisplay *d = _display;
    if (!d || !d->cb.on_window_location) return;
    if (!_window.visible && !_window.miniaturized && !_lastLocation.revision) return;
    HostWindowLocation location = {.revision = d->output_revision, .display_id = display_id(_window.screen)};
    BOOL visible = YES;
    for (NSWindow *window = _window; window && visible; window = window.parentWindow)
        visible = window.visible && !window.miniaturized;
    if (visible) {
        NSRect content = [_window convertRectToScreen:[_view convertRect:_view.bounds toView:nil]];
        NSRect surface = [_window convertRectToScreen:[_view convertRect:_view->_frameView.frame toView:nil]];
        location.bounds = desktop_rect(content, d->primary_screen_frame);
        location.surface = desktop_rect(surface, d->primary_screen_frame);
    }
    if (_lastLocation.revision == location.revision && _lastLocation.display_id == location.display_id &&
        !memcmp(&_lastLocation.bounds, &location.bounds, sizeof(location.bounds)) &&
        !memcmp(&_lastLocation.surface, &location.surface, sizeof(location.surface))) return;
    _lastLocation = location;
    d->cb.on_window_location(d->cb.ctx, _winId, location);
    for (NSWindow *child in _window.childWindows) {
        id delegate = child.delegate;
        if ([delegate isKindOfClass:VmiaWindowController.class]) [delegate updateOutputLocation];
    }
}

- (void)updatePopupWorkArea {
    if (!_display || !_window.screen) return;
    NSRect parent = [self geometryOnScreen];
    NSRect screen = _fullscreen ? _window.frame : _window.screen.visibleFrame;
    CGFloat left = NSMinX(screen) - NSMinX(parent);
    CGFloat top = NSMaxY(parent) - NSMaxY(screen);
    HostSurfaceRect rect = {
        (int32_t)ceil(left), (int32_t)ceil(top),
        (int32_t)(floor(left + NSWidth(screen)) - ceil(left)),
        (int32_t)(floor(top + NSHeight(screen)) - ceil(top))
    };
    if (!memcmp(&_popupWorkArea, &rect, sizeof(rect))) return;
    pthread_mutex_lock(&_display->frame_lock);
    int available = -1;
    for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
        uint32_t id = _display->popup_work_areas[i].win_id;
        if (id == _winId) { available = i; break; }
        if (!id && available < 0) available = i;
    }
    if (available >= 0) {
        _display->popup_work_areas[available].win_id = _winId;
        _display->popup_work_areas[available].rect = rect;
        _popupWorkArea = rect;
    }
    pthread_mutex_unlock(&_display->frame_lock);
    if (available >= 0 && _display->cb.on_popup_work_area_changed)
        _display->cb.on_popup_work_area_changed(_display->cb.ctx, _winId);
}

- (void)updatePopupPlacement {
    VmiaWindowController *parent = _popupParent;
    if (!parent) return;
    NSRect anchor = [parent geometryOnScreen];
    CGFloat width = NSWidth(_geometryRect), height = NSHeight(_geometryRect);
    NSRect geometry = NSMakeRect(NSMinX(anchor) + _popupOffset.x,
                                 NSMaxY(anchor) - _popupOffset.y - height, width, height);
    if (!NSEqualRects([self geometryOnScreen], geometry)) [self setGeometryOnScreen:geometry];
}

- (void)setSizeLimits:(HostWindowSizeLimits)limits {
    _view->_sizeLimits = limits;
    if (_maximized || _view->_fullscreenLayout) return;

    NSRect geometry = [self geometryOnScreen];
    NSSize size = [_view constrainedGeometrySize:geometry.size];
    if (NSEqualSizes(size, geometry.size)) return;

    if (_view->_resizeEdges & DISPLAY_EDGE_LEFT) geometry.origin.x = NSMaxX(geometry) - size.width;
    if (!(_view->_resizeEdges & DISPLAY_EDGE_TOP)) geometry.origin.y = NSMaxY(geometry) - size.height;
    geometry.size = size;
    [self setGeometryOnScreen:geometry];
}

- (void)applySurface:(NSRect)surface geometry:(NSRect)geometry kind:(HostWindowKind)kind timing:(HostFrameTiming)timing {
    NSRect previousFrame = _view->_frameView.frame;
    NSRect previousGeometry = _geometryRect;
    BOOL sameRootSize = NSEqualSizes(_view->_surfaceRect.size, surface.size);
    _geometryRect = geometry;
    _view->_surfaceRect = surface;
    _view->_frameInsets = surface_insets(surface, geometry);
    if (_view->_fullscreenLayout) {
        _kind = kind;
        _view->_subsurfaceBoundsChanged = NO;
        [_view layoutFrameView];
        if (!NSEqualRects(previousFrame, _view->_frameView.frame)) [self updateOutputLocation];
        return;
    }
    NSEdgeInsets insets = surface_insets(NSUnionRect(surface, _view->_subsurfaceBounds), geometry);
    BOOL tracking = _view->_resizeEdges != DISPLAY_EDGE_NONE || _view->_resizeReleasedAt != 0;
    BOOL adoptSize = tracking && timing.configure_serial != 0;
    BOOL resizeToFrame = adoptSize && !NSEqualSizes(geometry.size, [_view windowGeometry].size);
    BOOL resizing = tracking || _window.inLiveResize;
    BOOL deferPadding = resizing && !_view->_subsurfaceBoundsChanged &&
                        !adoptSize && !NSEqualSizes(geometry.size, [_view windowGeometry].size);
    BOOL resizeForTree = _view->_subsurfaceBoundsChanged && sameRootSize && !resizing &&
                         !NSEqualRects(previousGeometry, geometry);
    _view->_subsurfaceBoundsChanged = NO;
    if (resizeToFrame || _kind != kind || resizeForTree || (!deferPadding && !NSEdgeInsetsEqual(_view->_windowInsets, insets))) {
        // Preserve the visible top-left corner and size when decoration padding changes.
        NSRect visible = [self geometryOnScreen];
        if (resizeForTree) {
            visible.origin.x += NSMinX(geometry) - NSMinX(previousGeometry);
            visible.origin.y -= NSMaxY(geometry) - NSMaxY(previousGeometry);
            visible.size.width += NSWidth(geometry) - NSWidth(previousGeometry);
            visible.size.height += NSHeight(geometry) - NSHeight(previousGeometry);
            visible.size = [_view constrainedGeometrySize:visible.size];
        }
        if (adoptSize) {
            // Move the real window with its new pixels in the same transaction.
            // Keep the opposite edges at their positions from mouse-down.
            NSRect anchor = _view->_resizeStartGeometry;
            visible.size = geometry.size;
            visible.origin.x = (_view->_resizeFixedEdges & DISPLAY_EDGE_RIGHT) ?
                NSMaxX(anchor) - visible.size.width : NSMinX(anchor);
            visible.origin.y = (_view->_resizeFixedEdges & DISPLAY_EDGE_BOTTOM) ?
                NSMinY(anchor) : NSMaxY(anchor) - visible.size.height;
        }
        _applyingLayout = YES;
        if (_kind != kind) {
            _kind = kind;
            if (_window.styleMask != window_style(kind)) set_window_kind(_window, kind);
        }
        _view->_windowInsets = insets;
        _view->_resizeInView = is_client_decorated(kind) && !_maximized;
        if (adoptSize) {
            // The layer transaction already contains the new pixels.
            NSRect frame = frame_for_window_geometry(_window, visible, insets);
            if (!NSEqualRects(_window.frame, frame)) [_window setFrame:frame display:NO animate:NO];
        } else {
            [self setGeometryOnScreen:visible];
        }
        [self updateNativeControls];
        [self updatePopupWorkArea];
        _applyingLayout = NO;
    }
    [_view layoutFrameView];
    if (_view->_resizeReleasedAt && timing.resize_finished_us >= _view->_resizeReleasedAt)
        _view->_resizeReleasedAt = 0;
    [self updatePopupPlacement];
    if (!NSEqualRects(previousFrame, _view->_frameView.frame)) [self updateOutputLocation];
}

- (void)closeFromControl:(id)sender {
    (void)sender;
    if ([_window redirectToModalWindow]) return;
    if (_display && _display->cb.on_close) _display->cb.on_close(_display->cb.ctx, _winId);
}

- (void)minimizeFromControl:(id)sender {
    [_window miniaturize:sender];
}

- (void)zoomFromControl:(id)sender {
    (void)sender;
    [self setMaximized:!_maximized];
}

- (void)updateNativeControls {
    if (_kind != HOST_WINDOW_CLIENT_DECORATED_WITH_CONTROLS || _view->_fullscreenLayout) {
        for (NSButton *button in _nativeControls) [button removeFromSuperview];
        _nativeControls = nil;
        return;
    }
    if (!_nativeControls) {
        const SEL actions[] = {@selector(closeFromControl:), @selector(minimizeFromControl:), @selector(zoomFromControl:)};
        NSMutableArray<NSButton *> *buttons = [NSMutableArray arrayWithCapacity:3];
        for (size_t i = 0; i < sizeof(window_control_kinds) / sizeof(window_control_kinds[0]); ++i) {
            NSButton *button = [NSWindow standardWindowButton:window_control_kinds[i]
                                                forStyleMask:window_style(HOST_WINDOW_TITLED)];
            if (!button) return;
            button.target = self;
            button.action = actions[i];
            button.enabled = YES;
            [buttons addObject:button];
        }
        _nativeControls = buttons;
        for (NSButton *button in _nativeControls) [_view addSubview:button];
    }
    NSRect geometry = [_view windowGeometry];
    for (size_t i = 0; i < _nativeControls.count; ++i) {
        NSRect frame = _display->control_frames[i];
        _nativeControls[i].frame = NSOffsetRect(frame, NSMinX(geometry), NSMinY(geometry));
    }
}

- (void)setMaximized:(BOOL)maximized {
    if (_maximized == maximized || _fullscreenTransition || _fullscreen || [_window redirectToModalWindow]) return;
    _maximized = maximized;
    [_view cancelResize];
    _view->_frameAnchorEdges = DISPLAY_EDGE_NONE;
    _view->_resizeInView = is_client_decorated(_kind) && !maximized;
    if (maximized) {
        _savedFrame = [self geometryOnScreen];
        NSScreen *screen = _window.screen ?: NSScreen.mainScreen;
        if (screen && _kind == HOST_WINDOW_TITLED)
            [_window setFrame:screen.visibleFrame display:YES animate:NO];
        else if (screen)
            [self setGeometryOnScreen:screen.visibleFrame];
    } else if (!NSIsEmptyRect(_savedFrame)) {
        NSRect geometry = _savedFrame;
        geometry.size = [_view constrainedGeometrySize:geometry.size];
        geometry.origin.y = NSMaxY(_savedFrame) - geometry.size.height;
        [self setGeometryOnScreen:geometry];
    }
}

- (void)reportFullscreen {
    if (!_display || !_display->cb.on_fullscreen) return;
    NSSize size = [_view windowGeometry].size;
    _display->cb.on_fullscreen(_display->cb.ctx, _winId, (int32_t)size.width, (int32_t)size.height,
                               _fullscreen, _maximized);
}

- (void)setFullscreen:(BOOL)fullscreen onDisplay:(uint32_t)output {
    if (_fullscreenTransition) {
        _queuedFullscreen = fullscreen ? 1 : -1;
        _queuedFullscreenDisplay = output;
        return;
    }
    if (_fullscreen == fullscreen || (fullscreen && (_window.parentWindow || _window.modalWindow))) {
        [self reportFullscreen];
        return;
    }
    _fullscreenTransition = YES;
    // AppKit creates the Space for a borderless window but only fills it if the window is resizable.
    if (fullscreen) {
        _windowedGeometry = [self geometryOnScreen];
        _windowedInsets = _view->_windowInsets;
        if (output && output != display_id(_window.screen)) {
            for (NSScreen *screen in NSScreen.screens) {
                if (display_id(screen) != output) continue;
                NSRect area = screen.visibleFrame;
                NSSize size = NSMakeSize(MIN(NSWidth(_windowedGeometry), NSWidth(area)),
                                         MIN(NSHeight(_windowedGeometry), NSHeight(area)));
                [self setGeometryOnScreen:NSMakeRect(NSMidX(area) - size.width / 2,
                    NSMidY(area) - size.height / 2, size.width, size.height)];
                break;
            }
        }
        _window.styleMask |= NSWindowStyleMaskResizable;
    }
    [_window toggleFullScreen:nil];
}

- (void)windowWillEnterFullScreen:(NSNotification *)n {
    (void)n;
    if (!_fullscreenTransition) {
        _windowedGeometry = [self geometryOnScreen];
        _windowedInsets = _view->_windowInsets;
    }
    _fullscreenTransition = YES;
    _window.opaque = YES;
    _window.backgroundColor = NSColor.blackColor;
    _window.hasShadow = NO;
    _view->_windowInsets = NSEdgeInsetsMake(0, 0, 0, 0);
    _view->_fullscreenLayout = YES;
    _view->_resizeInView = NO;
    [_view cancelResize];
    _view->_frameAnchorEdges = _view->_resizeEdges = DISPLAY_EDGE_NONE;
    [_view updateResizeCursor:DISPLAY_EDGE_NONE];
    [_view layoutFrameView];
    [self updateNativeControls];
}

- (void)windowWillExitFullScreen:(NSNotification *)n {
    (void)n;
    _fullscreenTransition = YES;
}

- (void)finishFullscreen:(BOOL)fullscreen {
    _fullscreen = fullscreen;
    if (!fullscreen) {
        _view->_fullscreenLayout = NO;
        _view->_windowInsets = _windowedInsets;
        _view->_resizeInView = is_client_decorated(_kind) && !_maximized;
        set_window_kind(_window, _kind);
        if (!NSIsEmptyRect(_windowedGeometry)) [self setGeometryOnScreen:_windowedGeometry];
        [self setSizeLimits:_view->_sizeLimits];
    }
    [_view layoutFrameView];
    [self updateNativeControls];
    [self updatePopupWorkArea];
    [self updateOutputLocation];
    _fullscreenTransition = NO;
    [self reportFullscreen];
    if (!fullscreen && _display && _hasDeferredRelation) {
        _hasDeferredRelation = NO;
        attach_toplevel(_display, self, _deferredRelation, NO);
        refresh_modal_windows(_display);
    }
    int queued = _queuedFullscreen;
    _queuedFullscreen = 0;
    if (queued) [self setFullscreen:queued > 0 onDisplay:_queuedFullscreenDisplay];
}

- (void)windowDidEnterFullScreen:(NSNotification *)n {
    (void)n;
    [self finishFullscreen:YES];
}

- (void)windowDidExitFullScreen:(NSNotification *)n {
    (void)n;
    [self finishFullscreen:NO];
}

- (void)windowDidFailToEnterFullScreen:(NSWindow *)window {
    (void)window;
    [self finishFullscreen:NO];
}

- (void)windowDidFailToExitFullScreen:(NSWindow *)window {
    (void)window;
    [self finishFullscreen:YES];
}

- (NSSize)windowWillResize:(NSWindow *)window toSize:(NSSize)frameSize {
    if (_maximized || _fullscreenTransition || _fullscreen) return frameSize;
    NSEdgeInsets insets = _view->_windowInsets;
    NSSize content = [window contentRectForFrameRect:(NSRect){NSZeroPoint, frameSize}].size;
    NSSize size = NSMakeSize(content.width - insets.left - insets.right,
                             content.height - insets.top - insets.bottom);
    NSRect geometry = {NSZeroPoint, [_view constrainedGeometrySize:size]};
    return frame_for_window_geometry(window, geometry, insets).size;
}

- (void)notifyResize:(BOOL)resizing {
    if (_applyingLayout || _fullscreenTransition || !_display || !_display->cb.on_configure || !_view) return;
    NSSize size = [_view windowGeometry].size;
    _display->cb.on_configure(_display->cb.ctx, _winId, (int32_t)size.width, (int32_t)size.height,
                              _maximized ? 1 : 0, resizing ? 1 : 0);
}

- (void)windowWillStartLiveResize:(NSNotification *)n {
    (void)n;
    _nativeResizeStartFrame = _window.frame;
    _view->_frameAnchorEdges = DISPLAY_EDGE_NONE;
}

- (void)windowDidResize:(NSNotification *)n {
    (void)n;
    if (!_applyingLayout && _window.inLiveResize && !NSIsEmptyRect(_nativeResizeStartFrame)) {
        NSRect frame = _window.frame;
        if (NSWidth(frame) != NSWidth(_nativeResizeStartFrame) &&
            NSMinX(frame) != NSMinX(_nativeResizeStartFrame))
            _view->_frameAnchorEdges |= DISPLAY_EDGE_RIGHT;
        if (NSHeight(frame) != NSHeight(_nativeResizeStartFrame) &&
            NSMaxY(frame) != NSMaxY(_nativeResizeStartFrame))
            _view->_frameAnchorEdges |= DISPLAY_EDGE_BOTTOM;
        [_view layoutFrameView];
    }
    [self updatePopupWorkArea];
    [self updateOutputLocation];
    if (_view->_imeSession) [_view.inputContext invalidateCharacterCoordinates];
    if (_kind != HOST_WINDOW_POPUP)
        [self notifyResize:_window.inLiveResize || _view->_resizeEdges != DISPLAY_EDGE_NONE];
}

- (void)windowDidMove:(NSNotification *)n {
    (void)n;
    [self updatePopupWorkArea];
    [self updateOutputLocation];
    if (_view->_imeSession) [_view.inputContext invalidateCharacterCoordinates];
}

- (void)windowDidChangeScreen:(NSNotification *)n {
    (void)n;
    [self updatePopupWorkArea];
    [self updateOutputLocation];
    if (_view->_imeSession) [_view.inputContext invalidateCharacterCoordinates];
}

- (void)windowDidChangeBackingProperties:(NSNotification *)n {
    (void)n;
    if (_display) refresh_native_outputs(_display);
    [self updateOutputLocation];
}

- (void)windowDidMiniaturize:(NSNotification *)n {
    (void)n;
    [_view cancelResize];
    _view->_pointerInside = NO;
    [_view clearPointerCursor];
    [self updateOutputLocation];
}

- (void)windowDidDeminiaturize:(NSNotification *)n {
    (void)n;
    [self updateOutputLocation];
}

- (void)windowDidEndLiveResize:(NSNotification *)n {
    (void)n;
    _nativeResizeStartFrame = NSZeroRect;
    [_view layoutFrameView];
    [self notifyResize:NO];
}

- (BOOL)windowShouldClose:(NSWindow *)sender {
    (void)sender;
    if ([_window redirectToModalWindow]) return NO;
    if (!_clientClose || !_display || !_display->cb.on_close) return YES;
    _display->cb.on_close(_display->cb.ctx, _winId);
    return NO;
}

@end

// ============================================================================
// HAL Implementation
// ============================================================================

static void update_fullscreen_collection(VmiaWindowController *ctrl, BOOL auxiliary) {
    NSWindowCollectionBehavior behavior = ctrl->_window.collectionBehavior &
        ~(NSWindowCollectionBehaviorFullScreenPrimary | NSWindowCollectionBehaviorFullScreenAuxiliary);
    if (auxiliary) behavior |= NSWindowCollectionBehaviorFullScreenAuxiliary;
    else if (ctrl->_clientClose) behavior |= NSWindowCollectionBehaviorFullScreenPrimary;
    ctrl->_window.collectionBehavior = behavior;
}

static void refresh_modal_windows(CocoaDisplay *d) {
    NSArray<VmiaWindowController *> *windows = d->windows.allValues;
    for (VmiaWindowController *ctrl in windows) ctrl->_window.modalWindow = nil;
    for (VmiaWindowController *ctrl in windows) {
        if (!ctrl->_modal || (!ctrl->_window.visible && !ctrl->_window.miniaturized)) continue;
        for (VmiaWindow *parent = (VmiaWindow *)ctrl->_window.parentWindow; parent;
             parent = (VmiaWindow *)parent.parentWindow) {
            VmiaWindowController *previous = (VmiaWindowController *)parent.modalWindow.delegate;
            if (!previous || previous->_winId < ctrl->_winId) parent.modalWindow = ctrl->_window;
        }
    }
    for (VmiaWindowController *ctrl in windows) {
        if (!ctrl->_window.popup) continue;
        for (VmiaWindow *parent = (VmiaWindow *)ctrl->_window.parentWindow; parent;
             parent = (VmiaWindow *)parent.parentWindow) {
            if (!parent.modalWindow) continue;
            ctrl->_window.modalWindow = parent.modalWindow;
            break;
        }
    }
    VmiaWindow *key = (VmiaWindow *)NSApp.keyWindow;
    VmiaSurfaceView *cursorOwner = d->cursor_owner;
    if (((VmiaWindow *)cursorOwner.window).modalWindow) [cursorOwner clearPointerCursor];
    if (NSApp.active && [key isKindOfClass:VmiaWindow.class]) [key redirectToModalWindow];
}

static void attach_toplevel(CocoaDisplay *d, VmiaWindowController *ctrl, HostWindowRelation relation,
                            BOOL center_on_parent) {
    VmiaWindowController *parent = d->windows[@(relation.parent_id)];
    NSWindow *previous = ctrl->_window.parentWindow;
    ctrl->_modal = parent && relation.modal;
    if (previous == (parent ? parent->_window : nil)) return;
    [previous removeChildWindow:ctrl->_window];
    update_fullscreen_collection(ctrl, parent != nil);
    if (!parent) return;
    if (center_on_parent) {
        NSRect owner = [parent geometryOnScreen], child = [ctrl geometryOnScreen];
        child.origin = NSMakePoint(NSMidX(owner) - NSWidth(child) / 2, NSMidY(owner) - NSHeight(child) / 2);
        [ctrl setGeometryOnScreen:child];
    }
    [parent->_window addChildWindow:ctrl->_window ordered:NSWindowAbove];
}

static int hal_win_create(void *ctx, uint32_t win_id, const char *title, HostWindowKind kind,
                          HostSurfaceRect surface, HostSurfaceRect geometry, HostWindowSizeLimits limits,
                          int client_close, HostWindowRelation relation) {
    CocoaDisplay *d = ctx;
    if (!d) return -1;
    char *title_copy = strdup(title ? title : "VMIA");
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            NSRect surfaceRect = NSMakeRect(surface.x, surface.y, surface.width, surface.height);
            NSRect geometryRect = NSMakeRect(geometry.x, geometry.y, geometry.width, geometry.height);
            NSRect bounds = NSUnionRect(surfaceRect, geometryRect);
            NSRect primary = d->primary_screen_frame;
            NSRect rect = NSMakeRect(NSMinX(primary) + 120, NSMinY(primary) + 120, NSWidth(bounds), NSHeight(bounds));
            VmiaWindow *win = [[VmiaWindow alloc] initWithContentRect:rect
                                                            styleMask:window_style(kind)
                                                              backing:NSBackingStoreBuffered
                                                                defer:NO];
            win.title = [NSString stringWithUTF8String:title_copy ? title_copy : "VMIA"];
            win.releasedWhenClosed = NO;
            win.popup = kind == HOST_WINDOW_POPUP;
            set_window_kind(win, kind);

            VmiaSurfaceView *view = [[VmiaSurfaceView alloc] initWithFrame:NSMakeRect(0, 0, rect.size.width, rect.size.height)];
            view->_display = d;
            view->_winId = win_id;
            if (d->file_drop_dir >= 0) [view registerForDraggedTypes:@[NSPasteboardTypeFileURL]];
            view->_surfaceRect = surfaceRect;
            view->_windowInsets = surface_insets(bounds, geometryRect);
            view->_frameInsets = surface_insets(surfaceRect, geometryRect);
            view->_resizeInView = is_client_decorated(kind);
            [view layoutFrameView];
            win.contentView = view;

            VmiaWindowController *ctrl = [[VmiaWindowController alloc] init];
            ctrl->_display = d;
            ctrl->_winId = win_id;
            ctrl->_window = win;
            ctrl->_view = view;
            ctrl->_kind = kind;
            ctrl->_geometryRect = geometryRect;
            ctrl->_clientClose = client_close;
            win.delegate = ctrl;
            [ctrl setSizeLimits:limits];
            [ctrl updateNativeControls];
            update_fullscreen_collection(ctrl, win.popup);

            d->windows[@(win_id)] = ctrl;
            [win makeFirstResponder:view];
            if (!win.popup) {
                if (relation.parent_id) {
                    attach_toplevel(d, ctrl, relation, YES);
                } else if (NSScreen.screens.count) {
                    NSRect area = NSScreen.screens.firstObject.visibleFrame;
                    NSRect frame = win.frame;
                    [win setFrameOrigin:NSMakePoint(NSMidX(area) - NSWidth(frame) / 2,
                                                    NSMidY(area) - NSHeight(frame) / 2)];
                }
                [win makeKeyAndOrderFront:nil];
                if (ctrl->_modal) refresh_modal_windows(d);
                [ctrl updatePopupWorkArea];
                [ctrl updateOutputLocation];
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
    VmiaFrameJob *job = NULL;
    pthread_mutex_lock(&d->frame_lock);
    for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
        if (d->slots[i].win_id == win_id) {
            job = release_frame_slot_locked(&d->slots[i]);
            break;
        }
    }
    pthread_mutex_unlock(&d->frame_lock);
    finish_frame_job(d, job, 1);
    VmiaPresentation *presentation = d->presentation;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            CocoaDisplay *d = presentation.display;
            if (!d) return;
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl) {
                VmiaWindow *parent = (VmiaWindow *)ctrl->_window.parentWindow;
                BOOL restoreKey = parent && ctrl->_window.isKeyWindow && NSApp.active;
                [ctrl->_view cancelResize];
                [ctrl->_view clearPointerCursor];
                ctrl->_display = NULL;
                ctrl->_view->_display = NULL;
                ctrl->_window.delegate = nil;
                [parent removeChildWindow:ctrl->_window];
                [ctrl->_window close];
                [d->windows removeObjectForKey:@(win_id)];
                if (ctrl->_modal) refresh_modal_windows(d);
                if (restoreKey && ![parent redirectToModalWindow]) [parent makeKeyWindow];
            }
            pthread_mutex_lock(&d->frame_lock);
            for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
                if (d->popup_work_areas[i].win_id != win_id) continue;
                d->popup_work_areas[i].win_id = 0;
                d->popup_work_areas[i].rect = (HostSurfaceRect){0};
                break;
            }
            pthread_mutex_unlock(&d->frame_lock);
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

static void hal_win_set_file_drag_status(void *ctx, uint32_t window, uint64_t id, HostFileDragStatus status) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    pthread_mutex_lock(&d->drag_lock);
    if (d->file_drag_id == id && d->file_drag_window == window) {
        d->file_drag_status = status;
        pthread_cond_signal(&d->drag_changed);
    }
    pthread_mutex_unlock(&d->drag_lock);
}

static void hal_win_begin_file_export(void *ctx, uint32_t win_id, uint64_t id, const char *uri_list) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    @autoreleasepool {
        NSString *uris = [NSString stringWithUTF8String:uri_list];
        dispatch_async(dispatch_get_main_queue(), ^{
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            VmiaSurfaceView *view = ctrl ? ctrl->_view : nil;
            NSEvent *mouseDown = view ? view->_lastMouseDown : nil;
            if (!mouseDown || !(NSEvent.pressedMouseButtons & 1) || view->_resizeEdges || d->file_export ||
                !d->file_export_control || !uris) {
                if (d->cb.on_file_export) d->cb.on_file_export(d->cb.ctx, win_id, id, HOST_FILE_EXPORT_CANCELLED);
                return;
            }
            VmiaFileExport *export = [[VmiaFileExport alloc] initWithURIList:uris controlSocket:d->file_export_control
                report:^(HostFileExportStatus status) {
                    if (d->file_export_id != id) return;
                    if (d->cb.on_file_export) d->cb.on_file_export(d->cb.ctx, win_id, id, status);
                    if (status == HOST_FILE_EXPORT_FINISHED || status == HOST_FILE_EXPORT_CANCELLED) {
                        d->file_export_id = 0;
                        d->file_export = nil;
                    }
                }];
            if (!export) {
                if (d->cb.on_file_export) d->cb.on_file_export(d->cb.ctx, win_id, id, HOST_FILE_EXPORT_CANCELLED);
                return;
            }
            d->file_export_id = id;
            d->file_export = export;
            [export prepareWithCompletion:^(BOOL ready) {
                VmiaWindowController *current = d->windows[@(win_id)];
                if (!ready || !current || current->_view != view || view->_lastMouseDown != mouseDown ||
                    !(NSEvent.pressedMouseButtons & 1) || view->_resizeEdges) {
                    [export cancel];
                    return;
                }
                NSEvent *event = view->_lastMouseDrag ?: mouseDown;
                view->_lastMouseDown = nil;
                view->_lastMouseDrag = nil;
                [export beginInView:view event:event];
            }];
        });
    }
}

static void hal_win_cancel_file_export(void *ctx, uint32_t win_id, uint64_t id) {
    (void)win_id;
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        if (d->file_export_id != id) return;
        [d->file_export invalidate];
        d->file_export_id = 0;
        d->file_export = nil;
    });
}

static void hal_win_set_size_limits(void *ctx, uint32_t win_id, HostWindowSizeLimits limits) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [d->windows[@(win_id)] setSizeLimits:limits];
    });
}

static void hal_win_set_parent(void *ctx, uint32_t win_id, HostWindowRelation relation) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        VmiaWindowController *ctrl = d->windows[@(win_id)];
        if (!ctrl) return;
        if (ctrl->_fullscreen || ctrl->_fullscreenTransition) {
            ctrl->_hasDeferredRelation = YES;
            ctrl->_deferredRelation = relation;
            if (relation.parent_id) [ctrl setFullscreen:NO onDisplay:0];
            return;
        }
        attach_toplevel(d, ctrl, relation, NO);
        refresh_modal_windows(d);
    });
}

static void hal_win_place_popup(void *ctx, uint32_t win_id, uint32_t parent_id,
                                HostSurfaceRect geometry, int grabbed, int accepts_input) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            VmiaWindowController *parent = d->windows[@(parent_id)];
            if (!ctrl || !parent) return;
            ctrl->_popupParent = parent;
            ctrl->_popupOffset = NSMakePoint(geometry.x, geometry.y);
            [ctrl updatePopupPlacement];
            VmiaWindow *win = (VmiaWindow *)ctrl->_window;
            win.ignoresMouseEvents = !accepts_input;
            if (win.parentWindow) return;
            win.popupGrabbed = grabbed;
            [parent->_window addChildWindow:win ordered:NSWindowAbove];
            win.modalWindow = parent->_window.modalWindow;
            if (grabbed && NSApp.active) [win makeKeyAndOrderFront:nil];
            else [win orderFront:nil];
            [ctrl updatePopupWorkArea];
            [ctrl updateOutputLocation];
        }
    });
}

static HostSurfaceRect hal_win_popup_work_area(void *ctx, uint32_t win_id) {
    CocoaDisplay *d = ctx;
    HostSurfaceRect rect = {0};
    pthread_mutex_lock(&d->frame_lock);
    for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
        if (d->popup_work_areas[i].win_id != win_id) continue;
        rect = d->popup_work_areas[i].rect;
        break;
    }
    pthread_mutex_unlock(&d->frame_lock);
    return rect;
}

static void hal_win_begin_move(void *ctx, uint32_t win_id) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl && !ctrl->_fullscreen && !ctrl->_fullscreenTransition && !ctrl->_window.modalWindow &&
                ctrl->_view->_lastMouseDown) {
                [ctrl->_window performWindowDragWithEvent:ctrl->_view->_lastMouseDown];
                if (!(NSEvent.pressedMouseButtons & 1u) && ctrl->_view->_lastMouseDown) {
                    ctrl->_view->_lastMouseDown = nil;
                    if (d->cb.on_pointer_button)
                        d->cb.on_pointer_button(d->cb.ctx, win_id, DISPLAY_BTN_LEFT, 0, cocoa_now_ms());
                }
            }
        }
    });
}

static void hal_win_begin_resize(void *ctx, uint32_t win_id, uint32_t edges) {
    CocoaDisplay *d = ctx;
    if (!d || !edges) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        VmiaWindowController *ctrl = d->windows[@(win_id)];
        if (ctrl && !ctrl->_maximized && !ctrl->_fullscreen && !ctrl->_fullscreenTransition &&
            !ctrl->_window.modalWindow && (NSEvent.pressedMouseButtons & 1u)) {
            [ctrl->_view beginResize:edges fromEvent:ctrl->_view->_lastMouseDown guestStarted:YES];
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
        @autoreleasepool {
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            [ctrl setMaximized:maximized != 0];
        }
    });
}

static void hal_win_set_fullscreen(void *ctx, uint32_t win_id, int fullscreen, uint32_t output) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        [d->windows[@(win_id)] setFullscreen:fullscreen != 0 onDisplay:output];
    });
}

static NSCursor *bitmap_cursor(HostPointerCursor cursor, NSData *pixels) {
    CGDataProviderRef provider = CGDataProviderCreateWithCFData((__bridge CFDataRef)pixels);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CGBitmapInfo info = kCGBitmapByteOrder32Little |
        (cursor.has_alpha ? (CGBitmapInfo)kCGImageAlphaPremultipliedFirst : (CGBitmapInfo)kCGImageAlphaNoneSkipFirst);
    CGImageRef image = provider && space ? CGImageCreate((size_t)cursor.width, (size_t)cursor.height, 8, 32,
        (size_t)cursor.width * 4, space, info, provider, NULL, false, kCGRenderingIntentDefault) : NULL;
    NSCursor *result = nil;
    if (image) {
        NSImage *icon = [[NSImage alloc] initWithCGImage:image
                                                   size:NSMakeSize(cursor.logical_width, cursor.logical_height)];
        result = [[NSCursor alloc] initWithImage:icon hotSpot:NSMakePoint(cursor.hotspot_x, cursor.hotspot_y)];
        CGImageRelease(image);
    }
    if (provider) CGDataProviderRelease(provider);
    if (space) CGColorSpaceRelease(space);
    return result;
}

static NSCursor *hidden_cursor(void) {
    // A transparent cursor keeps hide/unhide state out of the application-wide cursor stack.
    static NSCursor *cursor;
    if (!cursor) {
        const uint32_t transparent = 0;
        HostPointerCursor image = {.width = 1, .height = 1, .logical_width = 1, .logical_height = 1, .has_alpha = 1};
        cursor = bitmap_cursor(image, [NSData dataWithBytes:&transparent length:sizeof(transparent)]);
    }
    return cursor;
}

static void hal_win_set_cursor(void *ctx, uint32_t win_id, HostPointerCursor cursor) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    @autoreleasepool {
        NSData *pixels = cursor.kind == HOST_CURSOR_BITMAP ? [[NSData alloc] initWithBytes:cursor.pixels
            length:(size_t)cursor.width * (size_t)cursor.height * 4] : nil;
        cursor.pixels = NULL;
        dispatch_async(dispatch_get_main_queue(), ^{
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (!ctrl) return;
            NSCursor *image = nil;
            if (cursor.kind == HOST_CURSOR_HIDDEN) image = hidden_cursor();
            else if (pixels) image = bitmap_cursor(cursor, pixels);
            [ctrl->_view setGuestCursor:image];
        });
    }
}

static void hal_win_set_text_input(void *ctx, uint32_t win_id, HostTextInputState state) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    @autoreleasepool {
        NSString *text = nil;
        NSRange selection = NSMakeRange(NSNotFound, 0);
        if (state.surrounding) {
            NSUInteger first = MIN(state.cursor, state.anchor), last = MAX(state.cursor, state.anchor);
            NSString *prefix = [[NSString alloc] initWithBytes:state.surrounding length:first encoding:NSUTF8StringEncoding];
            NSString *selected = [[NSString alloc] initWithBytes:state.surrounding + first length:last - first
                                                       encoding:NSUTF8StringEncoding];
            if (prefix && selected) {
                text = [NSString stringWithUTF8String:state.surrounding];
                if (text) selection = NSMakeRange(prefix.length, selected.length);
            }
        }
        state.surrounding = NULL;
        dispatch_async(dispatch_get_main_queue(), ^{
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            if (ctrl) [ctrl->_view setTextInputState:state surrounding:text selection:selection];
        });
    }
}

static void copy_pixel_rows(uint8_t *dst, size_t dst_stride, const uint8_t *src,
                            size_t src_stride, size_t row_bytes, size_t height) {
    if (dst_stride == row_bytes && src_stride == row_bytes) {
        memcpy(dst, src, row_bytes * height);
        return;
    }
    for (size_t row = 0; row < height; ++row)
        memcpy(dst + row * dst_stride, src + row * src_stride, row_bytes);
}

static void dump_frame_png(const VmiaFrameDump *frame, const char *path) {
    size_t row_bytes = frame->width * 4;
    CGColorSpaceRef space = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    CGDataProviderRef provider = CGDataProviderCreateWithData(NULL, frame->pixels, row_bytes * frame->height, NULL);
    CGBitmapInfo format = (CGBitmapInfo)kCGBitmapByteOrder32Little |
        (frame->has_alpha ? (CGBitmapInfo)kCGImageAlphaPremultipliedFirst
                          : (CGBitmapInfo)kCGImageAlphaNoneSkipFirst);
    CGImageRef image = space && provider ? CGImageCreate(frame->width, frame->height, 8, 32,
        row_bytes, space, format, provider, NULL, false, kCGRenderingIntentDefault) : NULL;
    if (image) {
        NSBitmapImageRep *rep = [[NSBitmapImageRep alloc] initWithCGImage:image];
        NSData *png = [rep representationUsingType:NSBitmapImageFileTypePNG properties:@{}];
        [png writeToFile:[NSString stringWithUTF8String:path] atomically:YES];
        CGImageRelease(image);
    }
    if (provider) CGDataProviderRelease(provider);
    if (space) CGColorSpaceRelease(space);
}

static void queue_frame_dump(CocoaDisplay *d, const void *pixels, size_t width, size_t height,
                             size_t stride, int has_alpha) {
    size_t row_bytes = width * 4;
    if (row_bytes > (SIZE_MAX - sizeof(VmiaFrameDump)) / height) return;
    VmiaFrameDump *frame = malloc(sizeof(*frame) + row_bytes * height);
    if (!frame) return;
    frame->width = width;
    frame->height = height;
    frame->has_alpha = has_alpha;
    copy_pixel_rows(frame->pixels, row_bytes, pixels, stride, row_bytes, height);

    // Guest buffers and IOSurfaces can be reused while the encoder is working.
    pthread_mutex_lock(&d->frame_lock);
    VmiaFrameDump *superseded = d->pending_dump;
    d->pending_dump = frame;
    int start_encoder = !d->dump_active;
    d->dump_active = 1;
    pthread_mutex_unlock(&d->frame_lock);
    free(superseded);

    if (!start_encoder) return;
    dispatch_async(d->dump_queue, ^{
        for (;;) {
            pthread_mutex_lock(&d->frame_lock);
            VmiaFrameDump *snapshot = d->pending_dump;
            d->pending_dump = NULL;
            if (!snapshot) d->dump_active = 0;
            pthread_mutex_unlock(&d->frame_lock);
            if (!snapshot) break;
            @autoreleasepool { dump_frame_png(snapshot, d->dump_png_path); }
            free(snapshot);
        }
    });
}

static void queue_present(CocoaDisplay *d, uint32_t win_id) {
    VmiaPresentation *presentation = d->presentation;
    dispatch_async(dispatch_get_main_queue(), ^{
        @autoreleasepool {
            CocoaDisplay *d = presentation.display;
            if (!d) return;
            VmiaWindowController *ctrl = d->windows[@(win_id)];
            VmiaSurfaceView *view = ctrl ? ctrl->_view : nil;
            IOSurfaceRef front = NULL;
            int32_t sc = 1;
            NSRect surface_rect = NSZeroRect;
            NSRect window_geometry = NSZeroRect;
            HostWindowKind window_kind = HOST_WINDOW_TITLED;
            HostFrameTiming timing = {0};
            BOOL discarded = NO;
            int alpha = 0;
            bool native = false;
            VmiaSubsurfaceTree *tree = NULL;
            pthread_mutex_lock(&d->frame_lock);
            for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
                if (d->slots[i].win_id == win_id) {
                    d->slots[i].present_queued = 0;
                    timing = d->slots[i].pending_timing;
                    d->slots[i].pending_timing = (HostFrameTiming){0};
                    // A preview copied just before mouse-up can still be queued here.
                    // Leave its child surfaces available to the next frame.
                    if (view && view->_resizeReleasedAt && timing.resize_finished_us < view->_resizeReleasedAt &&
                        !NSEqualSizes(d->slots[i].pending_geometry.size, [view windowGeometry].size)) {
                        discarded = YES;
                        break;
                    }
                    front = d->slots[i].ready;
                    if (front && view) {
                        CFRetain(front);
                        if (d->slots[i].displayed != front) {
                            if (d->slots[i].displayed) CFRelease(d->slots[i].displayed);
                            d->slots[i].displayed = (IOSurfaceRef)CFRetain(front);
                        }
                    } else {
                        front = NULL;
                    }
                    sc = d->slots[i].pending_scale;
                    surface_rect = d->slots[i].pending_surface_rect;
                    window_geometry = d->slots[i].pending_geometry;
                    window_kind = d->slots[i].pending_window_kind;
                    alpha = d->slots[i].pending_alpha;
                    native = d->slots[i].pending_native;
                    if (front) {
                        tree = d->slots[i].pending_tree;
                        d->slots[i].pending_tree = NULL;
                    }
                    break;
                }
            }
            pthread_mutex_unlock(&d->frame_lock);
            if (discarded && timing.commit_us && d->trace_resize)
                fprintf(stderr, "resize_trace stage=discard_present window=%u serial=%u stamp_us=%" PRIu64 "\n",
                        win_id, timing.configure_serial, cocoa_now_us());
            if (!front) { release_subsurface_tree(tree); return; }

            CALayer *layer = view ? view->_frameView.layer : nil;
            if (layer) {
                [CATransaction begin];
                [CATransaction setDisableActions:YES];
                layer.contentsScale = (CGFloat)(sc > 0 ? sc : 1);
                layer.opaque = alpha ? NO : YES;
                layer.contents = (__bridge id)front;
                if (tree) [ctrl->_view applySubsurfaceTree:tree];
                [ctrl applySurface:surface_rect geometry:window_geometry kind:window_kind timing:timing];
                [CATransaction commit];
                if (d->trace_frames)
                    fprintf(stderr, "%s %u %" PRIu64 "\n", native ? "vmia-iosurface-frame" : "vmia-frame",
                            win_id, cocoa_now_us());
                if (timing.commit_us) {
                    uint64_t stamp = cocoa_now_us();
                    double uncovered = [ctrl->_view uncoveredGeometryArea];
                    if (d->resize_trace.emit)
                        d->resize_trace.emit(d->resize_trace.ctx, (HostResizeEvent){
                            .stamp_us = stamp, .started_us = timing.commit_us, .window = win_id,
                            .serial = timing.configure_serial, .detail = (uint32_t)uncovered, .stage = HOST_RESIZE_SUBMIT});
                    if (d->trace_resize)
                        fprintf(stderr, "resize_trace stage=layer_submit window=%u serial=%u commit_us=%" PRIu64
                                        " stamp_us=%" PRIu64 " uncovered_pt2=%.0f\n",
                                win_id, timing.configure_serial, timing.commit_us, stamp, uncovered);
                }
            }

            CFRelease(front);
            release_subsurface_tree(tree);
        }
    });
}

static void set_window_layout(CocoaDisplay *d, uint32_t win_id, HostSurfaceRect geometry,
                              HostWindowKind kind, VmiaSubsurfaceTree *tree) {
    int need_dispatch = 0;
    pthread_mutex_lock(&d->frame_lock);
    for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
        VmiaFrameSlot *slot = &d->slots[i];
        if (slot->win_id != win_id) continue;
        ++slot->layout_revision;
        slot->pending_geometry = NSMakeRect(geometry.x, geometry.y, geometry.width, geometry.height);
        slot->pending_window_kind = kind;
        if (tree) {
            ++slot->tree_revision;
            release_subsurface_tree(slot->pending_tree);
            slot->pending_tree = tree;
            tree = NULL;
        }
        need_dispatch = !slot->present_queued;
        slot->present_queued = 1;
        break;
    }
    pthread_mutex_unlock(&d->frame_lock);
    release_subsurface_tree(tree);
    if (need_dispatch) queue_present(d, win_id);
}

static void hal_win_set_layout(void *ctx, uint32_t win_id, HostSurfaceRect geometry, HostWindowKind kind) {
    set_window_layout(ctx, win_id, geometry, kind, NULL);
}

static void hal_win_set_subsurfaces(void *ctx, uint32_t win_id, HostSurfaceRect geometry,
                                   HostWindowKind kind, const HostSurfaceTree *source) {
    VmiaSubsurfaceTree *tree = copy_subsurface_tree(source);
    if (tree) set_window_layout(ctx, win_id, geometry, kind, tree);
}

static void *hal_capture_surface_argb(void *ctx, const void *pixels,
                                      int32_t width, int32_t height, int32_t stride, int has_alpha) {
    (void)ctx;
    @autoreleasepool {
        IOSurfaceRef surface = create_bgra_iosurface(width, height);
        if (!surface) return NULL;
        if (IOSurfaceLock(surface, 0, NULL) != kIOReturnSuccess) { CFRelease(surface); return NULL; }
        uint8_t *dst = IOSurfaceGetBaseAddress(surface);
        size_t dst_stride = IOSurfaceGetBytesPerRow(surface);
        copy_pixel_rows(dst, dst_stride, pixels, (size_t)stride, (size_t)width * 4, (size_t)height);
        if (!has_alpha) {
            // XRGB places no restriction on its high byte. Core Animation uses premultiplied alpha.
            for (int32_t y = 0; y < height; ++y) {
                uint32_t *row = (uint32_t *)(dst + (size_t)y * dst_stride);
                for (int32_t x = 0; x < width; ++x) row[x] |= 0xff000000u;
            }
        }
        IOSurfaceUnlock(surface, 0, NULL);
        return (void *)surface;
    }
}

static void hal_release_surface_frame(void *ctx, void *frame) {
    (void)ctx;
    CFRelease(frame);
}

static VmiaFrameSlot *frame_slot(CocoaDisplay *d, uint32_t win_id) {
    for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i)
        if (d->slots[i].win_id == win_id) return &d->slots[i];
    return NULL;
}

static IOSurfaceRef reusable_frame_surface(IOSurfaceRef candidates[VMIA_SURFACES_PER_SLOT],
                                            const HostWindowFrame *frame) {
    IOSurfaceRef reusable = NULL;
    for (int i = 0; i < VMIA_SURFACES_PER_SLOT; ++i) {
        IOSurfaceRef surface = candidates[i];
        if (!surface) continue;
        if (!reusable && IOSurfaceGetWidth(surface) == (size_t)frame->width &&
            IOSurfaceGetHeight(surface) == (size_t)frame->height && !IOSurfaceIsInUse(surface))
            reusable = surface;
        else
            CFRelease(surface);
    }
    return reusable;
}

static IOSurfaceRef cache_frame_surface(VmiaFrameSlot *slot, IOSurfaceRef surface) {
    for (int i = 0; i < VMIA_SURFACES_PER_SLOT; ++i) {
        IOSurfaceRef cached = slot->surfs[i];
        if (cached && (cached == slot->ready || cached == slot->displayed)) continue;
        slot->surfs[i] = (IOSurfaceRef)CFRetain(surface);
        return cached;
    }
    return NULL;
}

static int prepare_window_frame(CocoaDisplay *d, VmiaFrameJob *job) {
    HostWindowFrame frame = job->frame;
    HostFrameTiming timing = frame.timing;
    uint64_t started = timing.commit_us ? cocoa_now_us() : 0;
    IOSurfaceRef candidates[VMIA_SURFACES_PER_SLOT] = {0};
    pthread_mutex_lock(&d->frame_lock);
    VmiaFrameSlot *slot = frame_slot(d, job->win_id);
    if (slot && !frame.native_surface) {
        for (int i = 0; i < VMIA_SURFACES_PER_SLOT; ++i) {
            IOSurfaceRef surface = slot->surfs[i];
            if (surface && surface != slot->ready && surface != slot->displayed)
                candidates[i] = (IOSurfaceRef)CFRetain(surface);
        }
    }
    pthread_mutex_unlock(&d->frame_lock);
    if (!slot) return 0;

    IOSurfaceRef surface = frame.native_surface ? (IOSurfaceRef)CFRetain(frame.native_surface) :
                            reusable_frame_surface(candidates, &frame);
    int allocated = !surface;
    if (allocated) surface = create_bgra_iosurface(frame.width, frame.height);
    if (!surface) return 0;
    uint64_t copied = 0;
    if (!frame.native_surface) {
        if (IOSurfaceLock(surface, 0, NULL) != kIOReturnSuccess) {
            CFRelease(surface);
            return 0;
        }
        copy_pixel_rows(IOSurfaceGetBaseAddress(surface), IOSurfaceGetBytesPerRow(surface), frame.pixels,
                        (size_t)frame.stride, (size_t)frame.width * 4, (size_t)frame.height);
        IOSurfaceUnlock(surface, 0, NULL);
        copied = started ? cocoa_now_us() : 0;
    }

    // The diagnostic dump also borrows the guest pixels.
    if (d->dump_queue && frame.pixels)
        queue_frame_dump(d, frame.pixels, frame.width, frame.height, frame.stride, frame.has_alpha);

    int dispatch = 0;
    IOSurfaceRef old_cached = NULL, old_ready = NULL;
    VmiaSubsurfaceTree *old_tree = NULL;
    pthread_mutex_lock(&d->frame_lock);
    int current = slot->win_id == job->win_id;
    if (current) {
        if (allocated) old_cached = cache_frame_surface(slot, surface);
        old_ready = slot->ready;
        slot->ready = (IOSurfaceRef)CFRetain(surface);
        slot->pending_scale = frame.scale > 0 ? frame.scale : 1;
        slot->pending_surface_rect = NSMakeRect(frame.surface.x, frame.surface.y, frame.surface.width, frame.surface.height);
        if (job->layout_revision == slot->layout_revision) {
            slot->pending_geometry = NSMakeRect(frame.geometry.x, frame.geometry.y, frame.geometry.width, frame.geometry.height);
            slot->pending_window_kind = frame.kind;
        }
        slot->pending_alpha = frame.has_alpha;
        slot->pending_native = frame.native_surface != NULL;
        slot->pending_timing = timing;
        if (job->tree && job->tree_revision == slot->tree_revision) {
            old_tree = slot->pending_tree;
            slot->pending_tree = job->tree;
            job->tree = NULL;
        }
        dispatch = !slot->present_queued;
        slot->present_queued = 1;
    }
    pthread_mutex_unlock(&d->frame_lock);
    release_subsurface_tree(old_tree);
    if (old_ready) CFRelease(old_ready);
    if (old_cached) CFRelease(old_cached);
    CFRelease(surface);

    if (copied && d->resize_trace.emit)
        d->resize_trace.emit(d->resize_trace.ctx, (HostResizeEvent){
            .stamp_us = copied, .started_us = started, .window = job->win_id,
            .serial = timing.configure_serial, .detail = (uint32_t)allocated, .stage = HOST_RESIZE_COPY});
    if (copied && d->trace_resize)
        fprintf(stderr, "resize_trace stage=copy window=%u serial=%u commit_us=%" PRIu64
                        " started_us=%" PRIu64 " stamp_us=%" PRIu64 " allocated=%d\n",
                job->win_id, timing.configure_serial, timing.commit_us, started, copied, allocated);
    if (dispatch) queue_present(d, job->win_id);
    return current;
}

static void process_frame_jobs(CocoaDisplay *d) {
    for (;;) {
        pthread_mutex_lock(&d->frame_lock);
        VmiaFrameSlot *next = NULL;
        for (int i = 0; i < VMIA_MAX_FRAME_SLOTS; ++i) {
            VmiaFrameSlot *slot = &d->slots[i];
            if (slot->job && (!next || slot->job->order < next->job->order)) next = slot;
        }
        if (!next) {
            d->frame_worker_scheduled = 0;
            pthread_mutex_unlock(&d->frame_lock);
            return;
        }
        VmiaFrameJob *job = next->job;
        next->job = NULL;
        pthread_mutex_unlock(&d->frame_lock);

        @autoreleasepool {
            int prepared = prepare_window_frame(d, job);
            finish_frame_job(d, job, !prepared);
        }
    }
}

static void hal_win_queue_frame(void *ctx, uint32_t win_id, HostWindowFrame frame,
                                const HostSurfaceTree *source, void (*complete)(void *), void *read) {
    CocoaDisplay *d = ctx;
    VmiaFrameJob *job = malloc(sizeof(*job));
    if (!job) { complete(read); return; }
    *job = (VmiaFrameJob){.win_id = win_id, .frame = frame, .tree = copy_subsurface_tree(source),
                          .complete = complete, .read = read};
    pthread_mutex_lock(&d->frame_lock);
    VmiaFrameSlot *slot = frame_slot(d, win_id);
    if (!slot) {
        slot = frame_slot(d, 0);
        if (slot) slot->win_id = win_id;
    }
    if (!slot) {
        pthread_mutex_unlock(&d->frame_lock);
        finish_frame_job(d, job, 1);
        return;
    }
    VmiaFrameJob *replaced = slot->job;
    job->layout_revision = slot->layout_revision;
    job->tree_revision = slot->tree_revision;
    // An unchanged scene is sent only once. Keep it when replacing its pixels.
    if (replaced && !job->tree && replaced->tree_revision == job->tree_revision) {
        job->tree = replaced->tree;
        replaced->tree = NULL;
    }
    job->order = ++d->next_frame_order;
    slot->job = job;
    int start_worker = !d->frame_worker_scheduled;
    d->frame_worker_scheduled = 1;
    pthread_mutex_unlock(&d->frame_lock);

    finish_frame_job(d, replaced, 1);
    if (start_worker) dispatch_async(d->frame_queue, ^{ process_frame_jobs(d); });
}

static void hal_drain_frames(void *ctx) {
    CocoaDisplay *d = ctx;
    dispatch_sync(d->frame_queue, ^{});
}

static void hal_clipboard_write(void *ctx, uint64_t revision, const HostClipboardData data[HOST_CLIPBOARD_FORMAT_COUNT]) {
    CocoaDisplay *d = ctx;
    if (!d) return;
    @autoreleasepool {
        NSMutableDictionary<NSNumber *, NSData *> *representations = [NSMutableDictionary dictionary];
        for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i)
            if (data[i].bytes) representations[@(i)] = [NSData dataWithBytes:data[i].bytes length:data[i].length];

        dispatch_async(dispatch_get_main_queue(), ^{
            @autoreleasepool {
                sync_pasteboard_from_host_main(d, 0);
                if (d->clipboard_revision != revision) return;
                NSPasteboardItem *item = [[NSPasteboardItem alloc] init];
                for (NSNumber *key in representations) {
                    HostClipboardFormat format = (HostClipboardFormat)key.unsignedIntValue;
                    NSPasteboardType type = clipboard_pasteboard_type(format);
                    NSData *bytes = representations[key];
                    if (format == HOST_CLIPBOARD_TEXT) {
                        NSString *text = [[NSString alloc] initWithData:bytes encoding:NSUTF8StringEncoding];
                        if (text) [item setString:text forType:type];
                    } else {
                        [item setData:bytes forType:type];
                    }
                }
                if (!item.types.count && representations.count) return;
                NSPasteboard *pb = [NSPasteboard generalPasteboard];
                // Keep any copy made by another macOS app while this guest selection was being read.
                if (pb.changeCount != d->last_pb_change_count) return;
                [pb clearContents];
                if (item.types.count) [pb writeObjects:@[item]];
                d->last_pb_change_count = pb.changeCount;
            }
        });
    }
}

static int hal_clipboard_copy(void *ctx, uint64_t *revision, HostClipboardData data[HOST_CLIPBOARD_FORMAT_COUNT],
                              int *has_files) {
    CocoaDisplay *d = ctx;
    if (!d) return 0;
    @autoreleasepool {
        pthread_mutex_lock(&d->clip_lock);
        uint64_t current = d->clipboard_revision;
        NSDictionary<NSNumber *, NSData *> *snapshot = d->clipboard_data;
        BOOL files = d->file_drop_dir >= 0 && d->clipboard_files != nil;
        pthread_mutex_unlock(&d->clip_lock);
        if (current == *revision) return 0;

        for (NSNumber *key in snapshot) {
            NSData *bytes = snapshot[key];
            void *copy = malloc(bytes.length ? bytes.length : 1);
            if (!copy) {
                for (size_t i = 0; i < HOST_CLIPBOARD_FORMAT_COUNT; ++i) {
                    free(data[i].bytes);
                    data[i] = (HostClipboardData){0};
                }
                return 0;
            }
            if (bytes.length) memcpy(copy, bytes.bytes, bytes.length);
            data[key.unsignedIntValue] = (HostClipboardData){.bytes = copy, .length = bytes.length};
        }
        *revision = current;
        *has_files = files;
        return 1;
    }
}

static int hal_clipboard_receive_files(void *ctx, uint64_t revision, int copied_files, int fd) {
    CocoaDisplay *d = ctx;
    @autoreleasepool {
        pthread_mutex_lock(&d->clip_lock);
        VmiaFileDrop *files = nil;
        if (d->clipboard_revision == revision && d->clipboard_file_requests < 8) {
            files = d->clipboard_files;
            if (files) ++d->clipboard_file_requests;
        }
        pthread_mutex_unlock(&d->clip_lock);
        if (!files) return 0;
        dispatch_async(d->file_drop_queue, ^{
            @autoreleasepool {
                [files writeClipboardTo:fd directory:d->file_drop_dir copiedFiles:copied_files];
                close(fd);
            }
            pthread_mutex_lock(&d->clip_lock);
            --d->clipboard_file_requests;
            pthread_mutex_unlock(&d->clip_lock);
        });
        return 1;
    }
}

static HostSurfaceRect hal_get_window_controls_area(void *ctx) {
    CocoaDisplay *display = ctx;
    return display->controls_area;
}

static HostDisplayOutput *hal_copy_outputs(void *ctx, size_t *count, uint64_t *revision) {
    CocoaDisplay *d = ctx;
    pthread_mutex_lock(&d->frame_lock);
    *count = d->output_count;
    *revision = d->output_revision;
    HostDisplayOutput *copy = *count ? malloc(*count * sizeof(*copy)) : NULL;
    if (copy) memcpy(copy, d->outputs, *count * sizeof(*copy));
    pthread_mutex_unlock(&d->frame_lock);
    return copy;
}

static void refresh_native_outputs(CocoaDisplay *d) {
    NSArray<NSScreen *> *screens = NSScreen.screens;
    NSRect primary = screens.count ? screens.firstObject.frame : NSZeroRect;
    HostDisplayOutput *outputs = screens.count ? calloc(screens.count, sizeof(*outputs)) : NULL;
    if (screens.count && !outputs) return;
    size_t count = 0;
    for (NSScreen *screen in screens) {
        CGDirectDisplayID id = display_id(screen);
        if (!id) continue;
        HostDisplayOutput *out = &outputs[count++];
        out->id = id;
        out->bounds = desktop_rect(screen.frame, primary);
        out->scale = d->scale_override ? d->scale_override : (int32_t)MAX(1, llround(screen.backingScaleFactor));
        CGSize mm = CGDisplayScreenSize(id);
        BOOL portrait = fmod(fabs(CGDisplayRotation(id)), 180.0) > 45.0;
        out->width_mm = (int32_t)llround(portrait ? mm.height : mm.width);
        out->height_mm = (int32_t)llround(portrait ? mm.width : mm.height);
        CGDisplayModeRef mode = CGDisplayCopyDisplayMode(id);
        if (mode) {
            out->refresh_mhz = (int32_t)llround(CGDisplayModeGetRefreshRate(mode) * 1000.0);
            CGDisplayModeRelease(mode);
        }
        if (![screen.localizedName getCString:out->description maxLength:sizeof(out->description)
                                     encoding:NSUTF8StringEncoding])
            strlcpy(out->description, "macOS display", sizeof(out->description));
    }

    pthread_mutex_lock(&d->frame_lock);
    if (d->output_revision && count == d->output_count && NSEqualRects(primary, d->primary_screen_frame) &&
        (!count || !memcmp(outputs, d->outputs, count * sizeof(*outputs)))) {
        pthread_mutex_unlock(&d->frame_lock);
        free(outputs);
        return;
    }
    free(d->outputs);
    d->outputs = outputs;
    d->output_count = count;
    d->primary_screen_frame = primary;
    ++d->output_revision;
    pthread_mutex_unlock(&d->frame_lock);

    if (d->cb.on_outputs_changed) d->cb.on_outputs_changed(d->cb.ctx);
    for (VmiaWindowController *ctrl in d->windows.objectEnumerator) {
        [ctrl updatePopupWorkArea];
        [ctrl updateOutputLocation];
    }
}

// ============================================================================
// Public CocoaDisplay API
// ============================================================================

@interface VmiaDocumentLaunch : NSObject <NSApplicationDelegate>
@property(nonatomic, copy) NSString *snapshot;
@property(nonatomic) BOOL rejected;
@end

@implementation VmiaDocumentLaunch
- (void)application:(NSApplication *)app openFiles:(NSArray<NSString *> *)files {
    NSString *path = files.count == 1 ? files.firstObject : nil;
    BOOL accepted = path && [self.snapshot isEqualToString:path];
    if (path && !self.snapshot && !self.rejected) {
        NSFileHandle *file = [NSFileHandle fileHandleForReadingAtPath:path];
        NSData *magic = [file readDataUpToLength:8 error:nil];
        [file closeFile];
        accepted = magic.length == 8 && !memcmp(magic.bytes, "VMIASNAP", 8);
        if (accepted) self.snapshot = path;
    }
    if (!accepted && !self.snapshot) self.rejected = YES;
    [app replyToOpenOrPrint:accepted ? NSApplicationDelegateReplySuccess : NSApplicationDelegateReplyFailure];
}

- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    NSApplication *app = notification.object;
    dispatch_async(dispatch_get_main_queue(), ^{
        [app stop:nil];
        NSEvent *wake = [NSEvent otherEventWithType:NSEventTypeApplicationDefined
                                         location:NSZeroPoint modifierFlags:0 timestamp:0 windowNumber:0
                                          context:nil subtype:0 data1:0 data2:0];
        [app postEvent:wake atStart:YES];
    });
}
@end

int cocoa_launch_snapshot(char *out, size_t capacity) {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        [app setActivationPolicy:NSApplicationActivationPolicyRegular];
        VmiaDocumentLaunch *launch = [VmiaDocumentLaunch new];
        app.delegate = launch;
        [app run];
        app.delegate = nil;
        if (!launch.rejected && !launch.snapshot) return 0;
        if (!launch.rejected && [launch.snapshot getFileSystemRepresentation:out maxLength:capacity]) return 1;
        NSAlert *alert = [NSAlert new];
        alert.messageText = @"VMIA could not open this snapshot";
        alert.informativeText = @"Open one VMIA session snapshot at a time.";
        [alert runModal];
        return -1;
    }
}

CocoaDisplay *cocoa_display_create(void) {
    CocoaDisplay *d = calloc(1, sizeof(*d));
    if (!d) return NULL;
    pthread_mutex_init(&d->frame_lock, NULL);
    pthread_mutex_init(&d->drag_lock, NULL);
    pthread_cond_init(&d->drag_changed, NULL);
    d->file_drop_dir = -1;
    pthread_mutex_init(&d->clip_lock, NULL);
    d->last_pb_change_count = -1;
    @autoreleasepool {
        [NSApplication sharedApplication];
        [NSApp setActivationPolicy:NSApplicationActivationPolicyRegular];
        d->windows = [[NSMutableDictionary alloc] init];
        d->presentation = [[VmiaPresentation alloc] init];
        d->presentation.display = d;
        d->frame_queue = dispatch_queue_create("vmia.frame-prepare",
            dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_USER_INTERACTIVE, 0));
        d->deactivate_observer = [NSNotificationCenter.defaultCenter
            addObserverForName:NSApplicationDidResignActiveNotification object:NSApp queue:nil
            usingBlock:^(NSNotification *notification) {
                (void)notification;
                VmiaSurfaceView *owner = d->cursor_owner;
                if (owner) {
                    owner->_pointerInside = NO;
                    [owner clearPointerCursor];
                }
                if (d->cb.on_deactivate) d->cb.on_deactivate(d->cb.ctx);
            }];
        measure_window_controls(d);

        const char *scale_env = getenv("VMIA_SCALE");
        if (scale_env) {
            long scale = strtol(scale_env, NULL, 10);
            if (scale > 0 && scale <= INT32_MAX) d->scale_override = (int32_t)scale;
        }
        refresh_native_outputs(d);
        d->screen_observer = [NSNotificationCenter.defaultCenter
            addObserverForName:NSApplicationDidChangeScreenParametersNotification object:NSApp queue:nil
            usingBlock:^(NSNotification *notification) {
                (void)notification;
                refresh_native_outputs(d);
            }];

        const char *dump = getenv("VMIA_GUI_DUMP_PNG");
        const char *trace = getenv("VMIA_RESIZE_TRACE");
        d->trace_resize = trace && strcmp(trace, "1") == 0;
        const char *frames = getenv("VMIA_FRAME_TRACE");
        d->trace_frames = frames && strcmp(frames, "1") == 0;
        if (dump && *dump) {
            snprintf(d->dump_png_path, sizeof(d->dump_png_path), "%s", dump);
            d->dump_queue = dispatch_queue_create("vmia.frame-dump",
                dispatch_queue_attr_make_with_qos_class(DISPATCH_QUEUE_SERIAL, QOS_CLASS_UTILITY, 0));
        }
        sync_pasteboard_from_host_main(d, 1);
    }
    return d;
}

int cocoa_display_configure_file_drop(CocoaDisplay *d, const char *guest_root, const char *guest_home) {
    d->file_drop_dir = guest_home ? vmia_file_drop_open_home(guest_home) : vmia_file_drop_open_directory(guest_root);
    if (d->file_drop_dir < 0) return -1;
    d->file_drop_queue = dispatch_queue_create("vmia.file-drop", DISPATCH_QUEUE_SERIAL);
    return 0;
}

void cocoa_display_configure_file_export(CocoaDisplay *d, const char *control) {
    d->file_export_control = [NSString stringWithUTF8String:control];
}

void cocoa_display_drain_file_drops(CocoaDisplay *d) {
    if (!d) return;
    if (d->file_drop_queue) dispatch_sync(d->file_drop_queue, ^{});
    [d->file_export waitForWrites];
}

void cocoa_display_set_resize_trace(CocoaDisplay *d, HostResizeTrace trace) {
    d->resize_trace = trace;
}

void cocoa_display_set_callbacks(CocoaDisplay *d, const HostDisplayCallbacks *cb) {
    if (d && cb) d->cb = *cb;
}

void cocoa_display_set_surface_port(CocoaDisplay *d, uint32_t port) {
    pthread_mutex_lock(&d->frame_lock);
    for (size_t i = 0; i < sizeof(d->surface_mailbox) / sizeof(*d->surface_mailbox); ++i) {
        if (d->surface_mailbox[i].token) CFRelease(d->surface_mailbox[i].native.surface);
        d->surface_mailbox[i].token = 0;
    }
    d->surface_port = port;
    pthread_mutex_unlock(&d->frame_lock);
}

static int take_native_surface_locked(CocoaDisplay *d, uint64_t token, HostNativeSurface *native) {
    if (!d->surface_port) return -1;
    for (size_t i = 0; i < sizeof(d->surface_mailbox) / sizeof(*d->surface_mailbox); ++i) {
        if (d->surface_mailbox[i].token == token) {
            *native = d->surface_mailbox[i].native;
            d->surface_mailbox[i].token = 0;
            return 0;
        }
    }
    for (size_t i = 0; i < sizeof(d->surface_mailbox) / sizeof(*d->surface_mailbox); ++i) {
        struct { VmiaSurfaceMessage frame; mach_msg_max_trailer_t trailer; } packet;
        VmiaSurfaceMessage *frame = &packet.frame;
        if (mach_msg(&frame->header, MACH_RCV_MSG | MACH_RCV_TIMEOUT, 0, sizeof(packet),
                     d->surface_port, 0, MACH_PORT_NULL) != KERN_SUCCESS) return -1;
        if (frame->header.msgh_id != VMIA_SURFACE_MESSAGE || frame->header.msgh_size != sizeof(*frame) ||
            !(frame->header.msgh_bits & MACH_MSGH_BITS_COMPLEX) || frame->body.msgh_descriptor_count != 1 ||
            frame->surface.type != MACH_MSG_PORT_DESCRIPTOR) {
            mach_msg_destroy(&frame->header);
            continue;
        }
        IOSurfaceRef io = IOSurfaceLookupFromMachPort(frame->surface.name);
        mach_port_deallocate(mach_task_self(), frame->surface.name);
        if (!io) continue;
        HostNativeSurface received = {io, (int32_t)IOSurfaceGetWidth(io), (int32_t)IOSurfaceGetHeight(io),
                                      !frame->opaque};
        uint64_t received_token = (uint64_t)frame->token_high << 32 | frame->token_low;
        if (received_token == token) { *native = received; return 0; }
        size_t slot = received_token % (sizeof(d->surface_mailbox) / sizeof(*d->surface_mailbox));
        if (d->surface_mailbox[slot].token) CFRelease(d->surface_mailbox[slot].native.surface);
        d->surface_mailbox[slot].token = received_token;
        d->surface_mailbox[slot].native = received;
    }
    return -1;
}

static int take_native_surface(void *context, uint64_t token, HostNativeSurface *native) {
    CocoaDisplay *d = context;
    pthread_mutex_lock(&d->frame_lock);
    int result = take_native_surface_locked(d, token, native);
    pthread_mutex_unlock(&d->frame_lock);
    return result;
}

static void release_native_surface(void *surface) {
    CFRelease(surface);
}

HostDisplayHal cocoa_display_hal(CocoaDisplay *d) {
    return (HostDisplayHal){
        .ctx                     = d,
        .take_native_surface     = d->surface_port ? take_native_surface : NULL,
        .release_native_surface  = release_native_surface,
        .win_create              = hal_win_create,
        .win_set_layout          = hal_win_set_layout,
        .win_set_size_limits     = hal_win_set_size_limits,
        .win_destroy             = hal_win_destroy,
        .win_set_title           = hal_win_set_title,
        .win_place_popup         = hal_win_place_popup,
        .win_popup_work_area     = hal_win_popup_work_area,
        .win_begin_move          = hal_win_begin_move,
        .win_begin_resize        = hal_win_begin_resize,
        .win_minimize            = hal_win_minimize,
        .win_set_maximized       = hal_win_set_maximized,
        .win_set_fullscreen      = hal_win_set_fullscreen,
        .win_set_parent          = hal_win_set_parent,
        .win_set_cursor          = hal_win_set_cursor,
        .win_set_text_input      = hal_win_set_text_input,
        .win_set_file_drag_status = hal_win_set_file_drag_status,
        .win_begin_file_export    = hal_win_begin_file_export,
        .win_cancel_file_export   = hal_win_cancel_file_export,
        .win_queue_frame         = hal_win_queue_frame,
        .drain_frames            = hal_drain_frames,
        .capture_surface_argb    = hal_capture_surface_argb,
        .release_surface_frame   = hal_release_surface_frame,
        .win_set_subsurfaces     = hal_win_set_subsurfaces,
        .get_window_controls_area = hal_get_window_controls_area,
        .copy_outputs            = hal_copy_outputs,
        .clipboard_write         = hal_clipboard_write,
        .clipboard_copy          = hal_clipboard_copy,
        .clipboard_receive_files = hal_clipboard_receive_files,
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
    hal_drain_frames(d);
    cocoa_display_set_surface_port(d, MACH_PORT_NULL);
    d->frame_queue = nil;
    d->presentation.display = NULL;
    d->presentation = nil;
    if (d->file_drop_queue) dispatch_sync(d->file_drop_queue, ^{});
    if (d->dump_queue) {
        dispatch_sync(d->dump_queue, ^{});
        d->dump_queue = nil;
    }
    @autoreleasepool {
        [NSNotificationCenter.defaultCenter removeObserver:d->deactivate_observer];
        d->deactivate_observer = nil;
        [NSNotificationCenter.defaultCenter removeObserver:d->screen_observer];
        d->screen_observer = nil;
        [d->cursor_owner clearPointerCursor];
        for (NSNumber *key in [d->windows allKeys]) {
            VmiaWindowController *ctrl = d->windows[key];
            [ctrl->_view cancelResize];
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
    free(d->outputs);
    pthread_mutex_unlock(&d->frame_lock);
    pthread_mutex_destroy(&d->frame_lock);
    pthread_mutex_lock(&d->clip_lock);
    d->clipboard_data = nil;
    d->clipboard_files = nil;
    pthread_mutex_unlock(&d->clip_lock);
    pthread_mutex_destroy(&d->clip_lock);
    if (d->file_drop_dir >= 0) close(d->file_drop_dir);
    d->file_drop_queue = nil;
    [d->file_export invalidate];
    d->file_export = nil;
    d->file_export_control = nil;
    pthread_cond_destroy(&d->drag_changed);
    pthread_mutex_destroy(&d->drag_lock);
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
