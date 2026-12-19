// VMIACompositor.m — Clean window-level compositor bridge for unmodified macOS AppKit/SwiftUI apps
// running under VMIA's cross-platform virtual WindowServer (macOS, Linux ARM64, Windows, Wasm).
//
// Architecture (Single Source of Truth):
// 1. Window Registry: Each visible NSWindow (normal or popup/menu) is never moved or fought against
//    AppKit's layout. Its exact virtual-screen top-left origin (VMIAScreenX/Y) and popup placement
//    (VMIAPopupParent/X/Y) are published on IOSurfaceCreate alongside VMIAWindowID.
// 2. Pure-Observer Event Hooks: Because core/task/darwin_windowserver.c encodes every pointer event
//    using the window's exact (VMIAScreenX, VMIAScreenY), SkyLight delivers 100% native, unmodified
//    NSEvent/CGEvent records to AppKit, SwiftUI, and NSMenu. VMIACompositor never forges NSEvents;
//    it only observes pointer state for +[NSEvent mouseLocation] / +[NSEvent pressedMouseButtons],
//    answers +[NSWindow windowNumberAtPoint:belowWindowWithWindowNumber:] in strict Z-order, and
//    consumes synthetic focus/resize control events.
// 3. Rendering: Primary path uses Apple's native CARenderer over VMIAMetal (zero-copy IOSurface
//    MTLTexture + dirty-rect skipping). Automatic portable CoreGraphics CPU fallback when Metal is
//    unavailable.

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <math.h>
#include <stdint.h>
#include <string.h>

enum { VMIA_MAX_WINDOWS = 32 };

typedef struct {
    NSInteger window_number;
    BOOL is_popup;
    int32_t screen_x;
    int32_t screen_y;
    NSInteger popup_parent;
    int32_t popup_x;
    int32_t popup_y;
    uint32_t width;
    uint32_t height;
    IOSurfaceRef surface;
    id<MTLTexture> mtl_tex;
    CARenderer *ca_renderer;
    CALayer *ca_wrapper;
    int rendered_frames;
    uint64_t last_cpu_hash;
} VmiaWindowSlot;

static VmiaWindowSlot g_slots[VMIA_MAX_WINDOWS];
static BOOL g_started = NO;
static BOOL g_in_tick = NO;
static BOOL g_tick_scheduled = NO;
static BOOL g_force_redraw = NO;
static BOOL g_did_activate = NO;
static BOOL g_app_focused = YES;

static NSPoint g_mouse_screen_pt = {0.0, 0.0};
static BOOL g_has_mouse_screen_pt = NO;
static NSUInteger g_pressed_buttons = 0;

static id<MTLDevice> g_mtl_device = nil;
static id<MTLCommandQueue> g_mtl_queue = nil;
static BOOL g_use_gpu = NO;
static NSTimer *g_timer = nil;

static IMP g_orig_orderWindow = NULL;
static IMP g_orig_miniaturize = NULL;
static IMP g_orig_nextEvent = NULL;
static IMP g_orig_sendEvent = NULL;
static IMP g_orig_mouseLocation = NULL;
static IMP g_orig_displayTimingForScreen = NULL;

static void vmia_compositor_tick(void);

static CGFloat vmia_screen_height(NSWindow *win) {
    NSScreen *scr = (win ? win.screen : nil) ?: [NSScreen mainScreen];
    return (scr && scr.frame.size.height > 0.0) ? scr.frame.size.height : 1080.0;
}

static void vmia_schedule_tick(BOOL force_redraw) {
    if (force_redraw) g_force_redraw = YES;
    if (g_tick_scheduled) return;
    g_tick_scheduled = YES;
    dispatch_async(dispatch_get_main_queue(), ^{
        g_tick_scheduled = NO;
        vmia_compositor_tick();
    });
}

// ============================================================================
// 1. Window Registry & Surface Lifecycle
// ============================================================================

static void vmia_release_slot(VmiaWindowSlot *slot) {
    slot->ca_renderer = nil;
    slot->ca_wrapper = nil;
    slot->mtl_tex = nil;
    if (slot->surface) {
        CFRelease(slot->surface);
        slot->surface = NULL;
    }
    slot->window_number = 0;
    slot->is_popup = NO;
    slot->screen_x = 0;
    slot->screen_y = 0;
    slot->popup_parent = 0;
    slot->popup_x = 0;
    slot->popup_y = 0;
    slot->width = 0;
    slot->height = 0;
    slot->rendered_frames = 0;
    slot->last_cpu_hash = 0;
}

static VmiaWindowSlot *vmia_find_or_alloc_slot(NSInteger win_num) {
    for (int i = 0; i < VMIA_MAX_WINDOWS; ++i) {
        if (g_slots[i].surface && g_slots[i].window_number == win_num) return &g_slots[i];
    }
    for (int i = 0; i < VMIA_MAX_WINDOWS; ++i) {
        if (!g_slots[i].surface) {
            vmia_release_slot(&g_slots[i]);
            g_slots[i].window_number = win_num;
            return &g_slots[i];
        }
    }
    return NULL;
}

static BOOL vmia_ensure_surface(VmiaWindowSlot *slot, uint32_t pw, uint32_t ph, uint32_t scale_int,
                                BOOL is_popup, int32_t sx, int32_t sy,
                                NSInteger popup_parent, int32_t px, int32_t py) {
    if (slot->surface && slot->width == pw && slot->height == ph &&
        slot->is_popup == is_popup && slot->screen_x == sx && slot->screen_y == sy &&
        slot->popup_parent == popup_parent && slot->popup_x == px && slot->popup_y == py) {
        return YES;
    }
    uint32_t bpr = (pw * 4u + 63u) & ~63u;
    NSMutableDictionary *props = [NSMutableDictionary dictionaryWithDictionary:@{
        (id)kIOSurfaceWidth: @(pw),
        (id)kIOSurfaceHeight: @(ph),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfaceBytesPerRow: @(bpr),
        (id)kIOSurfaceAllocSize: @((uint64_t)bpr * (uint64_t)ph),
        (id)kIOSurfacePixelFormat: @(0x42475241u), // 'BGRA'
        @"VMIAWindowID": @((uint32_t)slot->window_number),
        @"VMIAScale": @(scale_int),
        @"VMIAScreenX": @(sx),
        @"VMIAScreenY": @(sy),
    }];
    if (is_popup && popup_parent > 0) {
        props[@"VMIAPopupParent"] = @((uint32_t)popup_parent);
        props[@"VMIAPopupX"] = @(px);
        props[@"VMIAPopupY"] = @(py);
    }
    // Create replacement surface BEFORE releasing old one so kernel_darwin_surface_drop()
    // sees the window still alive and keeps the host window open across resizes/moves.
    IOSurfaceRef nextSurf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!nextSurf) return NO;
    slot->ca_renderer = nil;
    slot->ca_wrapper = nil;
    slot->mtl_tex = nil;
    if (slot->surface) CFRelease(slot->surface);
    slot->surface = nextSurf;
    slot->is_popup = is_popup;
    slot->screen_x = sx;
    slot->screen_y = sy;
    slot->popup_parent = popup_parent;
    slot->popup_x = px;
    slot->popup_y = py;
    slot->width = pw;
    slot->height = ph;
    slot->rendered_frames = 0;
    slot->last_cpu_hash = 0;
    return YES;
}

// ============================================================================
// 2. GPU (CARenderer over VMIAMetal) & Portable CPU Rendering
// ============================================================================

static BOOL vmia_render_gpu(CALayer *rootLayer, VmiaWindowSlot *slot,
                            CGFloat lw, CGFloat lh, uint32_t pw, uint32_t ph) {
    if (!g_use_gpu || !g_mtl_device || !g_mtl_queue || !rootLayer) return NO;
    @try {
        if (!slot->ca_renderer || !slot->mtl_tex) {
            Class caCls = NSClassFromString(@"CARenderer");
            if (!caCls || ![caCls respondsToSelector:@selector(rendererWithMTLTexture:options:)])
                return NO;
            MTLTextureDescriptor *td = [MTLTextureDescriptor
                texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                             width:pw
                                            height:ph
                                         mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex = [g_mtl_device newTextureWithDescriptor:td iosurface:slot->surface plane:0];
            if (!tex) return NO;
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            NSMutableDictionary *opts = [NSMutableDictionary dictionary];
            if (cs) {
                opts[kCARendererColorSpace] = (__bridge id)cs;
                CGColorSpaceRelease(cs);
            }
            opts[kCARendererMetalCommandQueue] = g_mtl_queue;
            CARenderer *renderer = [caCls rendererWithMTLTexture:tex options:opts];
            if (!renderer) return NO;
            slot->mtl_tex = tex;
            slot->ca_renderer = renderer;
        }
        CARenderer *renderer = slot->ca_renderer;
        CGFloat scale = (lw > 0.0) ? ((CGFloat)pw / lw) : 2.0;
        if (!slot->ca_wrapper) {
            CALayer *wrap = [CALayer layer];
            wrap.backgroundColor = NULL;
            wrap.masksToBounds = YES;
            slot->ca_wrapper = wrap;
        }
        CALayer *wrap = slot->ca_wrapper;
        [CATransaction begin];
        [CATransaction setDisableActions:YES];
        wrap.contentsScale = scale;
        wrap.bounds = CGRectMake(0, 0, lw, lh);
        wrap.position = CGPointMake((CGFloat)pw * 0.5, (CGFloat)ph * 0.5);
        wrap.transform = CATransform3DMakeScale(scale, -scale, 1.0);
        wrap.cornerRadius = slot->is_popup ? 12.0 : ((lw >= 160.0 && lh >= 160.0) ? 26.0 : 12.0);
        if (rootLayer.superlayer != wrap) [wrap addSublayer:rootLayer];
        [CATransaction commit];

        renderer.bounds = CGRectMake(0, 0, (CGFloat)pw, (CGFloat)ph);
        if (renderer.layer != wrap) renderer.layer = wrap;
        [CATransaction flush];

        [renderer beginFrameAtTime:CACurrentMediaTime() timeStamp:NULL];
        BOOL needFull = (slot->rendered_frames < 3 || g_force_redraw);
        if (needFull) [renderer addUpdateRect:renderer.bounds];
        if (CGRectIsEmpty(renderer.updateBounds) && !needFull) {
            [renderer endFrame];
            return YES;
        }
        [renderer render];
        [renderer endFrame];
        id<MTLCommandBuffer> syncCb = [g_mtl_queue commandBuffer];
        [syncCb commit];
        [syncCb waitUntilCompleted];
        if (IOSurfaceLock(slot->surface, 0, NULL) == kIOReturnSuccess) {
            ++slot->rendered_frames;
            IOSurfaceUnlock(slot->surface, 0, NULL);
        }
        return YES;
    } @catch (NSException *ex) {
        (void)ex;
        return NO;
    }
}

static uint64_t vmia_hash_sample(const uint8_t *buf, uint32_t bpr, uint32_t w, uint32_t h) {
    uint64_t hash = 14695981039346656037ULL;
    uint32_t sy = h > 64 ? h / 64 : 1;
    uint32_t sx = w > 64 ? w / 64 : 1;
    for (uint32_t y = 0; y < h; y += sy) {
        const uint8_t *row = buf + (size_t)y * bpr;
        for (uint32_t x = 0; x < w; x += sx) {
            uint32_t px = 0;
            memcpy(&px, row + (size_t)x * 4u, 4u);
            hash ^= px;
            hash *= 1099511628211ULL;
        }
    }
    return hash;
}

static void vmia_render_cpu(NSWindow *win, NSView *rootView, VmiaWindowSlot *slot,
                            CGFloat lw, CGFloat lh, uint32_t pw, uint32_t ph) {
    if (IOSurfaceLock(slot->surface, 0, NULL) != kIOReturnSuccess) return;
    uint8_t *base = (uint8_t *)IOSurfaceGetBaseAddress(slot->surface);
    if (!base) {
        IOSurfaceUnlock(slot->surface, 0, NULL);
        return;
    }
    size_t bpr = IOSurfaceGetBytesPerRow(slot->surface);
    memset(base, 0, bpr * ph);
    CGColorSpaceRef cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(
        base, pw, ph, 8, bpr, cs,
        (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst);
    CGColorSpaceRelease(cs);
    if (cg) {
        CGContextSetShouldAntialias(cg, true);
        CGContextSetAllowsAntialiasing(cg, true);
        CGContextSetShouldSmoothFonts(cg, true);
        CGContextSetInterpolationQuality(cg, kCGInterpolationHigh);
        CGContextSaveGState(cg);
        CGContextScaleCTM(cg, lw > 0 ? (CGFloat)pw / lw : 1.0, lh > 0 ? (CGFloat)ph / lh : 1.0);
        CGFloat radius = slot->is_popup ? 12.0 : ((lw >= 160.0 && lh >= 160.0) ? 26.0 : 12.0);
        CGPathRef clip = CGPathCreateWithRoundedRect(CGRectMake(0, 0, lw, lh), radius, radius, NULL);
        if (clip) {
            CGContextAddPath(cg, clip);
            CGContextClip(cg);
            CGPathRelease(clip);
        }
        CGFloat bgR = 0.14, bgG = 0.14, bgB = 0.15, bgA = 1.0;
        NSColor *bg = [win.backgroundColor colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
        if (bg) [bg getRed:&bgR green:&bgG blue:&bgB alpha:&bgA];
        if (bgA < 0.05) { bgR = 0.14; bgG = 0.14; bgB = 0.15; bgA = 1.0; }
        CGContextSetRGBFillColor(cg, bgR, bgG, bgB, bgA);
        CGContextFillRect(cg, CGRectMake(0, 0, lw, lh));
        NSGraphicsContext *nsCtx = [NSGraphicsContext graphicsContextWithCGContext:cg flipped:NO];
        if (nsCtx) {
            [NSGraphicsContext saveGraphicsState];
            [NSGraphicsContext setCurrentContext:nsCtx];
            @try { [rootView displayRectIgnoringOpacity:rootView.bounds inContext:nsCtx]; } @catch (NSException *ex) { (void)ex; }
            [NSGraphicsContext restoreGraphicsState];
        }
        if (rootView.layer) {
            @try { [rootView.layer renderInContext:cg]; } @catch (NSException *ex) { (void)ex; }
        }
        CGContextRestoreGState(cg);
        CGContextFlush(cg);
        CGContextRelease(cg);
    }
    uint64_t h = vmia_hash_sample(base, (uint32_t)bpr, pw, ph);
    if (h != slot->last_cpu_hash || slot->rendered_frames < 2) {
        slot->last_cpu_hash = h;
        ++slot->rendered_frames;
    }
    IOSurfaceUnlock(slot->surface, 0, NULL);
}

static void vmia_compositor_tick(void) {
    @autoreleasepool {
        if (!NSApp || g_in_tick) return;
        g_in_tick = YES;
        @try {
            NSArray<NSWindow *> *wins = [NSApp windows];
            NSWindow *mainNormal = nil;
            for (NSWindow *cand in wins) {
                if (cand && cand.contentView && cand.isVisible &&
                    cand.level == NSNormalWindowLevel &&
                    cand.frame.size.width >= 32.0 && cand.frame.size.height >= 32.0) {
                    mainNormal = cand;
                    break;
                }
            }
            NSInteger seen[VMIA_MAX_WINDOWS];
            int n_seen = 0;
            for (NSWindow *win in wins) {
                if (!win || !win.contentView || !win.isVisible) continue;
                NSRect frame = win.frame;
                if (frame.size.width < 32.0 || frame.size.height < 32.0) continue;
                BOOL isNormal = (win.level == NSNormalWindowLevel);
                BOOL isPopup = (!isNormal && win.level > NSNormalWindowLevel &&
                                win.level <= NSPopUpMenuWindowLevel &&
                                win.alphaValue >= 0.05 &&
                                frame.size.width <= 1200.0 && frame.size.height <= 1000.0);
                if (!isNormal && !isPopup) continue;

                NSView *rootView = win.contentView.superview ?: win.contentView;
                NSRect b = rootView.bounds;
                if (b.size.width < 32.0 || b.size.height < 32.0) {
                    rootView = win.contentView;
                    b = rootView.bounds;
                }
                if (b.size.width < 32.0 || b.size.height < 32.0) continue;

                CGFloat screenH = vmia_screen_height(win);
                int32_t sx = (int32_t)llround(frame.origin.x);
                int32_t sy = (int32_t)llround(screenH - (frame.origin.y + frame.size.height));
                NSInteger popupParent = 0;
                int32_t px = 0, py = 0;
                if (isPopup && mainNormal && mainNormal != win) {
                    NSRect mf = mainNormal.frame;
                    popupParent = mainNormal.windowNumber;
                    px = (int32_t)llround(frame.origin.x - mf.origin.x);
                    py = (int32_t)llround((mf.origin.y + mf.size.height) - (frame.origin.y + frame.size.height));
                }

                if (n_seen < VMIA_MAX_WINDOWS) seen[n_seen++] = win.windowNumber;
                CGFloat scale = win.backingScaleFactor;
                if (scale < 2.0 || scale > 3.0) scale = 2.0;
                uint32_t pw = (uint32_t)(b.size.width * scale + 0.5);
                uint32_t ph = (uint32_t)(b.size.height * scale + 0.5);
                if (pw > 3840) pw = 3840;
                if (ph > 2160) ph = 2160;

                VmiaWindowSlot *slot = vmia_find_or_alloc_slot(win.windowNumber);
                if (!slot || !vmia_ensure_surface(slot, pw, ph, (uint32_t)llround(scale), isPopup, sx, sy, popupParent, px, py))
                    continue;
                if (!vmia_render_gpu(rootView.layer, slot, b.size.width, b.size.height, pw, ph)) {
                    vmia_render_cpu(win, rootView, slot, b.size.width, b.size.height, pw, ph);
                }
            }
            // Reap slots for closed/hidden windows so their host popup/secondary window closes immediately.
            for (int i = 0; i < VMIA_MAX_WINDOWS; ++i) {
                if (!g_slots[i].surface) continue;
                NSInteger wid = g_slots[i].window_number;
                BOOL alive = NO;
                for (int j = 0; j < n_seen; ++j) {
                    if (seen[j] == wid) { alive = YES; break; }
                }
                if (!alive) {
                    for (NSWindow *w in wins) {
                        if (w && w.windowNumber == wid && w.isMiniaturized) { alive = YES; break; }
                    }
                }
                if (!alive) vmia_release_slot(&g_slots[i]);
            }
        } @finally {
            g_force_redraw = NO;
            g_in_tick = NO;
        }
    }
}

// ============================================================================
// 3. Pure-Observer Event & AppKit Query Hooks
// ============================================================================

static BOOL vmia_isActive(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return g_app_focused;
}

static BOOL vmia_isKeyWindow(NSWindow *self, SEL _cmd) {
    (void)_cmd;
    return g_app_focused && self.isVisible;
}

static BOOL vmia_isMainWindow(NSWindow *self, SEL _cmd) {
    (void)_cmd;
    return g_app_focused && self.isVisible && self.level == NSNormalWindowLevel;
}

static NSPoint vmia_mouseLocation(id self, SEL _cmd) {
    if (g_has_mouse_screen_pt) return g_mouse_screen_pt;
    if (g_orig_mouseLocation) return ((NSPoint (*)(id, SEL))g_orig_mouseLocation)(self, _cmd);
    return NSZeroPoint;
}

static NSUInteger vmia_pressedMouseButtons(id self, SEL _cmd) {
    (void)self; (void)_cmd;
    return g_pressed_buttons;
}

static id vmia_displayTimingForScreen(id self, SEL _cmd, NSInteger screenNumber, uint64_t interval) {
    id r = g_orig_displayTimingForScreen
               ? ((id (*)(id, SEL, NSInteger, uint64_t))g_orig_displayTimingForScreen)(self, _cmd, screenNumber, interval)
               : nil;
    if (r) return r;
    SEL genSel = NSSelectorFromString(@"genericDisplayTiming");
    if ([self respondsToSelector:genSel]) {
        return ((id (*)(id, SEL))objc_msgSend)(self, genSel);
    }
    return nil;
}

static NSInteger vmia_windowNumberAtPoint(id self, SEL _cmd, NSPoint point, NSInteger belowWin) {
    (void)self; (void)_cmd;
    if (!NSApp) return 0;
    NSWindow *belowRef = (belowWin > 0) ? [NSApp windowWithWindowNumber:belowWin] : nil;
    if (belowWin > 0 && !belowRef) return 0;
    NSWindow *best = nil;
    for (NSWindow *w in [NSApp windows]) {
        if (!w || !w.isVisible || w.alphaValue < 0.05) continue;
        if (!NSPointInRect(point, w.frame)) continue;
        if (belowRef) {
            if (w.level > belowRef.level) continue;
            if (w.level == belowRef.level && w.windowNumber >= belowWin) continue;
        }
        if (!best || w.level > best.level ||
            (w.level == best.level && w.windowNumber > best.windowNumber)) {
            best = w;
        }
    }
    return best ? best.windowNumber : 0;
}

static void vmia_swizzled_miniaturize(NSWindow *self, SEL _cmd, id sender) {
    (void)_cmd;
    (void)sender;
    g_pressed_buttons &= ~(NSUInteger)(1u << 0);
    for (int i = 0; i < VMIA_MAX_WINDOWS; ++i) {
        if (g_slots[i].surface && g_slots[i].window_number == self.windowNumber) {
            IOSurfaceSetValue(g_slots[i].surface, CFSTR("VMIAMinimize"), kCFBooleanTrue);
            return;
        }
    }
    if (g_orig_miniaturize) ((void (*)(id, SEL, id))g_orig_miniaturize)(self, _cmd, sender);
}

static void vmia_swizzled_orderWindow(NSWindow *self, SEL _cmd, NSWindowOrderingMode place, NSInteger otherWin) {
    ((void (*)(id, SEL, NSWindowOrderingMode, NSInteger))g_orig_orderWindow)(self, _cmd, place, otherWin);
    if (place != NSWindowOut) {
        if (!g_did_activate && NSApp) {
            g_did_activate = YES;
            [[NSNotificationCenter defaultCenter] postNotificationName:NSApplicationDidBecomeActiveNotification
                                                                object:NSApp];
        }
        if (self.level == NSNormalWindowLevel) {
            [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidBecomeKeyNotification object:self];
            [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidBecomeMainNotification object:self];
        }
        vmia_compositor_tick();
    } else {
        vmia_schedule_tick(NO);
    }
}

static BOOL vmia_handle_control_event(NSApplication *app, NSEvent *event) {
    if (!event || event.type != NSEventTypeApplicationDefined) return NO;
    CGEventRef cgEv = event.CGEvent;
    CGPoint raw = cgEv ? CGEventGetLocation(cgEv) : CGPointZero;
    if (event.subtype == 0x5646 || raw.x == -1000.0 || event.locationInWindow.x == -1000.0) {
        BOOL focused = (event.subtype == 0x5646)
                           ? (event.data1 != 0)
                           : ((raw.x == -1000.0) ? (raw.y != 0.0) : (event.locationInWindow.y != 0.0));
        if (g_app_focused != focused) {
            g_app_focused = focused;
            NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
            [nc postNotificationName:(focused ? NSApplicationDidBecomeActiveNotification
                                              : NSApplicationDidResignActiveNotification)
                              object:app];
            for (NSWindow *w in [app windows]) {
                if (!w || !w.isVisible || w.level != NSNormalWindowLevel) continue;
                [nc postNotificationName:(focused ? NSWindowDidBecomeKeyNotification
                                                  : NSWindowDidResignKeyNotification)
                                  object:w];
                [nc postNotificationName:(focused ? NSWindowDidBecomeMainNotification
                                                  : NSWindowDidResignMainNotification)
                                  object:w];
            }
            vmia_schedule_tick(YES);
        }
        return YES;
    }
    if (raw.x == -2000.0) {
        NSPoint sz = event.locationInWindow;
        if (sz.x >= 64.0 && sz.y >= 64.0) {
            NSWindow *rw = [app windowWithWindowNumber:event.windowNumber];
            if (rw && rw.isVisible && rw.level == NSNormalWindowLevel) {
                NSRect cur = rw.frame;
                NSRect target = NSMakeRect(cur.origin.x, NSMaxY(cur) - sz.y, sz.x, sz.y);
                if (fabs(cur.size.width - sz.x) > 1.0 || fabs(cur.size.height - sz.y) > 1.0) {
                    [rw setFrame:target display:YES];
                    vmia_schedule_tick(YES);
                }
            }
        }
        return YES;
    }
    return NO;
}

static void vmia_observe_pointer_event(NSEvent *ev) {
    if (!ev) return;
    NSEventType et = ev.type;
    if (et == NSEventTypeLeftMouseDown) g_pressed_buttons |= (1u << 0);
    else if (et == NSEventTypeLeftMouseUp) g_pressed_buttons &= ~(NSUInteger)(1u << 0);
    else if (et == NSEventTypeRightMouseDown) g_pressed_buttons |= (1u << 1);
    else if (et == NSEventTypeRightMouseUp) g_pressed_buttons &= ~(NSUInteger)(1u << 1);
    else if (et == NSEventTypeOtherMouseDown) g_pressed_buttons |= (1u << 2);
    else if (et == NSEventTypeOtherMouseUp) g_pressed_buttons &= ~(NSUInteger)(1u << 2);
    if (et == NSEventTypeLeftMouseDown || et == NSEventTypeLeftMouseUp ||
        et == NSEventTypeLeftMouseDragged || et == NSEventTypeRightMouseDown ||
        et == NSEventTypeRightMouseUp || et == NSEventTypeRightMouseDragged ||
        et == NSEventTypeOtherMouseDown || et == NSEventTypeOtherMouseUp ||
        et == NSEventTypeOtherMouseDragged || et == NSEventTypeMouseMoved) {
        CGEventRef cgEv = ev.CGEvent;
        if (cgEv) {
            CGPoint raw = CGEventGetLocation(cgEv);
            CGFloat screenH = vmia_screen_height(ev.window);
            g_mouse_screen_pt = NSMakePoint(raw.x, screenH - raw.y);
            g_has_mouse_screen_pt = YES;
        }
    }
}

static NSEvent *vmia_swizzled_nextEvent(NSApplication *self, SEL _cmd, NSEventMask mask,
                                        NSDate *expiration, NSRunLoopMode mode, BOOL deqFlag) {
    for (int guard = 0; guard < 16; ++guard) {
        NSEvent *ev = ((NSEvent *(*)(id, SEL, NSEventMask, NSDate *, NSRunLoopMode, BOOL))g_orig_nextEvent)(
            self, _cmd, mask, expiration, mode, deqFlag);
        if (!ev) return nil;
        if (vmia_handle_control_event(self, ev)) {
            if (!deqFlag) {
                (void)((NSEvent *(*)(id, SEL, NSEventMask, NSDate *, NSRunLoopMode, BOOL))g_orig_nextEvent)(
                    self, _cmd, mask, [NSDate distantPast], mode, YES);
            }
            continue;
        }
        vmia_observe_pointer_event(ev);
        if (ev.type == NSEventTypeLeftMouseDown || ev.type == NSEventTypeLeftMouseUp ||
            ev.type == NSEventTypeKeyDown) {
            vmia_schedule_tick(YES);
        }
        return ev;
    }
    return nil;
}

static void vmia_swizzled_sendEvent(NSApplication *self, SEL _cmd, NSEvent *event) {
    ((void (*)(id, SEL, NSEvent *))g_orig_sendEvent)(self, _cmd, event);
    if (event && (event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeLeftMouseUp ||
                  event.type == NSEventTypeKeyDown)) {
        vmia_schedule_tick(NO);
    }
}

// ============================================================================
// 4. Bootstrap
// ============================================================================

static void vmia_compositor_start(void) {
    if (g_started) return;
    g_started = YES;
    g_mtl_device = MTLCreateSystemDefaultDevice();
    if (g_mtl_device) {
        g_mtl_queue = [g_mtl_device newCommandQueue];
        g_use_gpu = (g_mtl_queue != nil);
    }

    Method m;
    if ((m = class_getInstanceMethod([NSWindow class], @selector(orderWindow:relativeTo:))))
        g_orig_orderWindow = method_setImplementation(m, (IMP)vmia_swizzled_orderWindow);
    if ((m = class_getInstanceMethod([NSWindow class], @selector(miniaturize:))))
        g_orig_miniaturize = method_setImplementation(m, (IMP)vmia_swizzled_miniaturize);
    if ((m = class_getInstanceMethod([NSApplication class], @selector(nextEventMatchingMask:untilDate:inMode:dequeue:))))
        g_orig_nextEvent = method_setImplementation(m, (IMP)vmia_swizzled_nextEvent);
    if ((m = class_getInstanceMethod([NSApplication class], @selector(sendEvent:))))
        g_orig_sendEvent = method_setImplementation(m, (IMP)vmia_swizzled_sendEvent);
    if ((m = class_getInstanceMethod([NSApplication class], @selector(isActive))))
        method_setImplementation(m, (IMP)vmia_isActive);
    if ((m = class_getInstanceMethod([NSWindow class], @selector(isKeyWindow))))
        method_setImplementation(m, (IMP)vmia_isKeyWindow);
    if ((m = class_getInstanceMethod([NSWindow class], @selector(isMainWindow))))
        method_setImplementation(m, (IMP)vmia_isMainWindow);
    if ((m = class_getClassMethod([NSEvent class], @selector(mouseLocation))))
        g_orig_mouseLocation = method_setImplementation(m, (IMP)vmia_mouseLocation);
    if ((m = class_getClassMethod([NSEvent class], @selector(pressedMouseButtons))))
        method_setImplementation(m, (IMP)vmia_pressedMouseButtons);
    if ((m = class_getClassMethod([NSWindow class], @selector(windowNumberAtPoint:belowWindowWithWindowNumber:))))
        method_setImplementation(m, (IMP)vmia_windowNumberAtPoint);
    Class dtCls = NSClassFromString(@"NSDisplayTiming");
    if (dtCls && (m = class_getClassMethod(dtCls, NSSelectorFromString(@"displayTimingForScreenNumber:targetUpdateInterval:"))))
        g_orig_displayTimingForScreen = method_setImplementation(m, (IMP)vmia_displayTimingForScreen);

    [[NSNotificationCenter defaultCenter]
        addObserverForName:NSApplicationDidFinishLaunchingNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    vmia_compositor_tick();
                    if (!g_timer) {
                        g_timer = [NSTimer timerWithTimeInterval:0.033
                                                         repeats:YES
                                                           block:^(NSTimer *t) {
                                                               (void)t;
                                                               vmia_compositor_tick();
                                                           }];
                        [[NSRunLoop mainRunLoop] addTimer:g_timer forMode:NSRunLoopCommonModes];
                    }
                }];
}

__attribute__((constructor))
static void vmia_compositor_init(void) {
    if (!NSClassFromString(@"NSApplication")) return;
    vmia_compositor_start();
}
