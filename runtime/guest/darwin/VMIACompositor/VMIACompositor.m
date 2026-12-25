// VMIACompositor.m — Clean window-level compositor bridge for unmodified macOS AppKit/SwiftUI apps
// running under VMIA's cross-platform virtual WindowServer (macOS, Linux ARM64, Windows, Wasm).
//
// Architecture (Single Source of Truth):
// 1. Window Registry: Each visible NSWindow (normal or popup/menu) is never moved or fought against
//    AppKit's layout. Its exact virtual-screen top-left origin (VMIAScreenX/Y) and popup placement
//    (VMIAPopupParent/X/Y) are published on IOSurfaceCreate alongside VMIAWindowID.
// 2. Pure-Observer Event Hooks: Because personality/darwin/windowserver.c encodes every pointer event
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
#include <unistd.h>

enum { VMIA_MAX_WINDOWS = 32 };

typedef struct {
    NSInteger window_number;
    BOOL is_popup;
    BOOL is_borderless;
    int32_t screen_x;
    int32_t screen_y;
    NSInteger popup_parent;
    int32_t popup_x;
    int32_t popup_y;
    uint32_t width;
    uint32_t height;
    uint32_t scale;
    IOSurfaceRef surface;
    id<MTLTexture> mtl_tex;
    CARenderer *ca_renderer;
    CALayer *ca_wrapper;
    int rendered_frames;
    uint64_t last_cpu_hash;
    uint64_t last_catalyst_hash;
    CFTimeInterval last_catalyst_time;
} VmiaWindowSlot;

static VmiaWindowSlot g_slots[VMIA_MAX_WINDOWS];
static BOOL g_started = NO;
static BOOL g_in_tick = NO;
static BOOL g_tick_scheduled = NO;
static BOOL g_force_redraw = NO;
static BOOL g_did_activate = NO;
static BOOL g_app_focused = YES;
static NSInteger g_key_window_number = 0;
static BOOL g_making_key = NO;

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
    slot->last_catalyst_hash = 0;
    slot->last_catalyst_time = 0.0;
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
    slot->scale = scale_int ? scale_int : 2u;
    slot->rendered_frames = 0;
    slot->last_cpu_hash = 0;
    slot->last_catalyst_hash = 0;
    slot->last_catalyst_time = 0.0;
    return YES;
}

// ============================================================================
// 2. GPU (CARenderer over VMIAMetal) & Portable CPU Rendering
// ============================================================================

// Find a CALayerHost inside an AppKit UINSWindow's layer tree (Mac Catalyst scene host).
static CALayer *vmia_find_layer_host(CALayer *layer, Class hostCls, int depth) {
    if (!layer || !hostCls || depth > 16) return nil;
    if ([layer isKindOfClass:hostCls]) return layer;
    for (CALayer *sub in layer.sublayers) {
        CALayer *found = vmia_find_layer_host(sub, hostCls, depth + 1);
        if (found) return found;
    }
    return nil;
}

static uint64_t vmia_hash_sample(const uint8_t *buf, uint32_t bpr, uint32_t w, uint32_t h);
static BOOL vmia_has_metal_rt_surfs(void);
static void vmia_blit_metal_layers(CALayer *rootLayer, VmiaWindowSlot *slot,
                                   CGFloat lw, CGFloat lh, uint32_t pw, uint32_t ph, BOOL force);

// Composite Mac Catalyst UIWindowScene windows into a local CALayer placed at the
// CALayerHost position inside UINSWindow, so CARenderer composites UIKit/SwiftUI
// scene content underneath AppKit's Liquid Glass toolbar without remote WindowServer.
static void vmia_update_catalyst_scene_overlay(CALayer *rootLayer, VmiaWindowSlot *slot,
                                               CGFloat lw, CGFloat lh,
                                               uint32_t pw, uint32_t ph) {
    Class uiAppCls = NSClassFromString(@"UIApplication");
    Class hostCls = NSClassFromString(@"CALayerHost");
    if (!uiAppCls || !hostCls || !rootLayer || !slot || pw == 0 || ph == 0) return;

    CFTimeInterval now = CACurrentMediaTime();
    if (slot->last_catalyst_time > 0.0 && (now - slot->last_catalyst_time) < 0.10) return;

    CALayer *host = vmia_find_layer_host(rootLayer, hostCls, 0);
    if (!host || !host.superlayer) return;

    id uiApp = ((id (*)(id, SEL))objc_msgSend)(uiAppCls, @selector(sharedApplication));
    SEL scenesSel = NSSelectorFromString(@"connectedScenes");
    if (!uiApp || ![uiApp respondsToSelector:scenesSel]) return;
    NSSet *scenes = ((NSSet *(*)(id, SEL))objc_msgSend)(uiApp, scenesSel);
    if (!scenes || scenes.count == 0) return;

    NSMutableArray *visibleWins = [NSMutableArray array];
    SEL winsSel = NSSelectorFromString(@"windows");
    SEL hiddenSel = @selector(isHidden);
    SEL alphaSel = NSSelectorFromString(@"alpha");
    for (id sc in scenes) {
        if (!sc || ![sc respondsToSelector:winsSel]) continue;
        NSArray *uws = ((NSArray *(*)(id, SEL))objc_msgSend)(sc, winsSel);
        for (id uw in uws) {
            if (!uw) continue;
            BOOL hidden = [uw respondsToSelector:hiddenSel]
                              ? ((BOOL (*)(id, SEL))objc_msgSend)(uw, hiddenSel)
                              : NO;
            CGFloat alpha = [uw respondsToSelector:alphaSel]
                                ? ((CGFloat (*)(id, SEL))objc_msgSend)(uw, alphaSel)
                                : 1.0;
            if (!hidden && alpha > 0.01) [visibleWins addObject:uw];
        }
    }
    if (visibleWins.count == 0) return;

    SEL levelSel = NSSelectorFromString(@"windowLevel");
    [visibleWins sortUsingComparator:^NSComparisonResult(id a, id b) {
        CGFloat la = [a respondsToSelector:levelSel] ? ((CGFloat (*)(id, SEL))objc_msgSend)(a, levelSel) : 0.0;
        CGFloat lb = [b respondsToSelector:levelSel] ? ((CGFloat (*)(id, SEL))objc_msgSend)(b, levelSel) : 0.0;
        if (la < lb) return NSOrderedAscending;
        if (la > lb) return NSOrderedDescending;
        return NSOrderedSame;
    }];

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    size_t bpr = (size_t)pw * 4u;
    CGContextRef cg = CGBitmapContextCreate(
        NULL, pw, ph, 8, bpr, cs,
        (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst);
    if (cs) CGColorSpaceRelease(cs);
    if (!cg) return;

    CGContextClearRect(cg, CGRectMake(0, 0, (CGFloat)pw, (CGFloat)ph));
    CGFloat sx = (lw > 0.0) ? ((CGFloat)pw / lw) : 2.0;
    CGFloat sy = (lh > 0.0) ? ((CGFloat)ph / lh) : 2.0;
    CGContextSaveGState(cg);
    // UIWindow.layer uses top-down coordinates (y=0 at top); CGBitmapContext is bottom-up.
    CGContextTranslateCTM(cg, 0.0, (CGFloat)ph);
    CGContextScaleCTM(cg, sx, -sy);

    SEL layoutSel = NSSelectorFromString(@"layoutIfNeeded");
    for (id uw in visibleWins) {
        @try {
            if ([uw respondsToSelector:layoutSel]) {
                ((void (*)(id, SEL))objc_msgSend)(uw, layoutSel);
            }
            CALayer *ul = ((CALayer *(*)(id, SEL))objc_msgSend)(uw, @selector(layer));
            if (ul) [ul renderInContext:cg];
        } @catch (NSException *ex) {
            (void)ex;
        }
    }
    CGContextRestoreGState(cg);

    slot->last_catalyst_time = now;
    const uint8_t *px = (const uint8_t *)CGBitmapContextGetData(cg);
    uint64_t h = px ? vmia_hash_sample(px, (uint32_t)bpr, pw, ph) : 0;
    if (h != 0 && h == slot->last_catalyst_hash) {
        CGContextRelease(cg);
        return;
    }
    slot->last_catalyst_hash = h;

    CGImageRef img = CGBitmapContextCreateImage(cg);
    CGContextRelease(cg);
    if (!img) return;

    // Attach to the CALayerHost's container (UINSSceneView's backing layer) so AppKit's
    // toolbar layer remains above it in Z-order.
    CALayer *container = host.superlayer.superlayer ?: host.superlayer;
    CALayer *overlay = nil;
    for (CALayer *sub in container.sublayers) {
        if ([sub.name isEqualToString:@"VMIACatalystSceneLayer"]) {
            overlay = sub;
            break;
        }
    }
    if (!overlay) {
        overlay = [CALayer layer];
        overlay.name = @"VMIACatalystSceneLayer";
        [container insertSublayer:overlay above:host.superlayer ?: host];
    }
    overlay.frame = CGRectMake(0, 0, lw, lh);
    overlay.contentsScale = sx;
    overlay.contents = (__bridge id)img;
    CGImageRelease(img);
}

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
        wrap.cornerRadius = slot->is_borderless ? 0.0 : (slot->is_popup ? 12.0 : ((lw >= 160.0 && lh >= 160.0) ? 26.0 : 12.0));
        if (slot->is_borderless) {
            wrap.borderWidth = 1.0;
            CGColorRef bc = CGColorCreateGenericRGB(0.62, 0.62, 0.62, 1.0);
            wrap.borderColor = bc;
            if (bc) CGColorRelease(bc);
        } else {
            wrap.borderWidth = 0.0;
            wrap.borderColor = NULL;
        }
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
            vmia_blit_metal_layers(rootLayer, slot, lw, lh, pw, ph, YES);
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
        CGFloat radius = slot->is_borderless ? 0.0 : (slot->is_popup ? 12.0 : ((lw >= 160.0 && lh >= 160.0) ? 26.0 : 12.0));
        if (radius > 0.0) {
            CGPathRef clip = CGPathCreateWithRoundedRect(CGRectMake(0, 0, lw, lh), radius, radius, NULL);
            if (clip) {
                CGContextAddPath(cg, clip);
                CGContextClip(cg);
                CGPathRelease(clip);
            }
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
                slot->is_borderless = (!isPopup && ((win.styleMask & NSWindowStyleMaskTitled) == 0));
                // Flush AppKit layout and TextKit 1 / drawRect: views (e.g. Stickies NSTextView)
                // into their backing CALayers before CARenderer composites the layer tree.
                @try {
                    [rootView layoutSubtreeIfNeeded];
                    [win displayIfNeeded];
                } @catch (NSException *ex) {
                    (void)ex;
                }
                if (rootView.layer) {
                    [CATransaction begin];
                    [CATransaction setDisableActions:YES];
                    vmia_update_catalyst_scene_overlay(rootView.layer, slot, b.size.width, b.size.height, pw, ph);
                    [CATransaction commit];
                }
                if (!vmia_render_gpu(rootView.layer, slot, b.size.width, b.size.height, pw, ph)) {
                    vmia_render_cpu(win, rootView, slot, b.size.width, b.size.height, pw, ph);
                }
                if (rootView.layer && vmia_has_metal_rt_surfs()) {
                    vmia_blit_metal_layers(rootView.layer, slot, b.size.width, b.size.height, pw, ph, NO);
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
    if (g_making_key || !g_app_focused || !self.isVisible) return NO;
    if (g_key_window_number > 0 && self.level == NSNormalWindowLevel) {
        return self.windowNumber == g_key_window_number;
    }
    return YES;
}

static BOOL vmia_isMainWindow(NSWindow *self, SEL _cmd) {
    (void)_cmd;
    if (!g_app_focused || !self.isVisible || self.level != NSNormalWindowLevel) return NO;
    if (g_key_window_number > 0) return self.windowNumber == g_key_window_number;
    return YES;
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
            g_key_window_number = self.windowNumber;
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
        NSWindow *targetWin = (focused && event.windowNumber > 0)
                                  ? [app windowWithWindowNumber:event.windowNumber]
                                  : nil;
        if (targetWin && targetWin.isVisible && targetWin.level == NSNormalWindowLevel &&
            g_key_window_number != targetWin.windowNumber) {
            NSInteger prev = g_key_window_number;
            g_key_window_number = targetWin.windowNumber;
            if (prev > 0) {
                NSWindow *pw = [app windowWithWindowNumber:prev];
                if (pw) [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidResignKeyNotification object:pw];
            }
            [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidBecomeKeyNotification object:targetWin];
            vmia_schedule_tick(YES);
        }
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
    NSWindow *evWin = nil;
    if (event) {
        evWin = event.window;
        if (!evWin && event.windowNumber > 0) evWin = [self windowWithWindowNumber:event.windowNumber];
        if (!evWin && g_key_window_number > 0) evWin = [self windowWithWindowNumber:g_key_window_number];
        if ((event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeKeyDown) &&
            evWin && evWin.isVisible && evWin.level == NSNormalWindowLevel &&
            evWin.windowNumber != g_key_window_number) {
            g_key_window_number = evWin.windowNumber;
            [[NSNotificationCenter defaultCenter] postNotificationName:NSWindowDidBecomeKeyNotification object:evWin];
        }
    }
    if (event && event.type == NSEventTypeKeyDown &&
        !(event.modifierFlags & NSEventModifierFlagCommand) &&
        ![self keyWindow] && evWin && evWin.isVisible) {
        NSString *chars = event.characters;
        if ([evWin.firstResponder isKindOfClass:[NSTextView class]] && chars.length > 0 &&
            [chars characterAtIndex:0] >= 0x20) {
            [(NSTextView *)evWin.firstResponder insertText:chars replacementRange:NSMakeRange(NSNotFound, 0)];
            [(NSTextView *)evWin.firstResponder setNeedsDisplay:YES];
        } else {
            [evWin sendEvent:event];
        }
    } else {
        ((void (*)(id, SEL, NSEvent *))g_orig_sendEvent)(self, _cmd, event);
    }
    if (event && (event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeLeftMouseUp ||
                  event.type == NSEventTypeKeyDown || event.type == NSEventTypeMouseMoved)) {
        vmia_schedule_tick(YES);
    }
}

// ============================================================================
// 3b. Virtual Desktop Pixel Readback (Digital Color Meter / ScreenCaptureKit)
// ============================================================================

@interface VmiaScreenshotOutput : NSObject {
    CGImageRef _img;
}
- (instancetype)initWithImage:(CGImageRef)img;
- (CGImageRef)sdrImage;
- (CGImageRef)hdrImage;
@end

@implementation VmiaScreenshotOutput
- (instancetype)initWithImage:(CGImageRef)img {
    if ((self = [super init])) {
        _img = img ? CGImageRetain(img) : NULL;
    }
    return self;
}
- (void)dealloc {
    if (_img) CGImageRelease(_img);
}
- (CGImageRef)sdrImage { return _img; }
- (CGImageRef)hdrImage { return _img; }
@end

// Composites the virtual desktop backdrop + all visible VMIA window IOSurfaces into a
// CGImageRef for a top-left screen-coordinate capture rectangle (used by Digital Color Meter).
static CGImageRef vmia_capture_virtual_rect(CGRect reqRect) {
    static CGImageRef s_cached_img = NULL;
    static CGRect s_cached_rect = {{0, 0}, {0, 0}};
    static CFTimeInterval s_cached_time = 0.0;
    CFTimeInterval now = CACurrentMediaTime();
    if (s_cached_img && CGRectEqualToRect(s_cached_rect, reqRect) && (now - s_cached_time) < 0.20) {
        return CGImageRetain(s_cached_img);
    }
    CGFloat w = reqRect.size.width;
    CGFloat h = reqRect.size.height;
    if (w <= 0.0 || h <= 0.0 || isinf(w) || isinf(h)) {
        reqRect = CGRectMake(0, 0, 1440, 900);
        w = 1440.0;
        h = 900.0;
    }
    CGFloat scale = 2.0;
    size_t pw = (size_t)llround(w * scale);
    size_t ph = (size_t)llround(h * scale);
    if (pw < 1) pw = 1;
    if (ph < 1) ph = 1;
    if (pw > 3840) pw = 3840;
    if (ph > 2160) ph = 2160;

    CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    if (!cs) cs = CGColorSpaceCreateDeviceRGB();
    CGContextRef cg = CGBitmapContextCreate(
        NULL, pw, ph, 8, pw * 4u, cs,
        (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst);
    if (!cg) {
        if (cs) CGColorSpaceRelease(cs);
        return NULL;
    }
    // Paint a smooth macOS virtual desktop backdrop so off-window sampling has real color.
    uint8_t *dst = (uint8_t *)CGBitmapContextGetData(cg);
    if (dst) {
        for (size_t y = 0; y < ph; ++y) {
            CGFloat sy = (reqRect.origin.y + (CGFloat)y / scale) / 900.0;
            if (sy < 0.0) sy = 0.0;
            if (sy > 1.0) sy = 1.0;
            uint8_t r = (uint8_t)(42.0 + sy * 48.0);
            uint8_t g = (uint8_t)(88.0 + sy * 62.0);
            uint8_t b = (uint8_t)(148.0 + sy * 58.0);
            uint8_t *row = dst + y * pw * 4u;
            for (size_t x = 0; x < pw; ++x) {
                row[x * 4u + 0u] = b;
                row[x * 4u + 1u] = g;
                row[x * 4u + 2u] = r;
                row[x * 4u + 3u] = 255u;
            }
        }
    }
    // Composite visible window IOSurfaces directly into dst (zero full-window CGImage copy,
    // so 30fps small-rect sampling in Digital Color Meter stays <5% CPU).
    if (dst) {
        for (int i = 0; i < VMIA_MAX_WINDOWS; ++i) {
            VmiaWindowSlot *s = &g_slots[i];
            if (!s->window_number || !s->surface || !s->width || !s->height) continue;
            CGFloat sc = s->scale ? (CGFloat)s->scale : 2.0;
            CGRect wr = CGRectMake((CGFloat)s->screen_x, (CGFloat)s->screen_y,
                                   (CGFloat)s->width / sc, (CGFloat)s->height / sc);
            if (!CGRectIntersectsRect(wr, reqRect)) continue;
            if (IOSurfaceLock(s->surface, kIOSurfaceLockReadOnly, NULL) != kIOReturnSuccess) continue;
            const uint8_t *base = (const uint8_t *)IOSurfaceGetBaseAddress(s->surface);
            size_t bpr = IOSurfaceGetBytesPerRow(s->surface);
            if (base) {
                for (size_t y = 0; y < ph; ++y) {
                    CGFloat gy = reqRect.origin.y + (CGFloat)y / scale;
                    int sy = (int)floor((gy - wr.origin.y) * sc);
                    if (sy < 0 || sy >= (int)s->height) continue;
                    const uint8_t *srow = base + (size_t)sy * bpr;
                    uint8_t *drow = dst + y * pw * 4u;
                    for (size_t x = 0; x < pw; ++x) {
                        CGFloat gx = reqRect.origin.x + (CGFloat)x / scale;
                        int sx = (int)floor((gx - wr.origin.x) * sc);
                        if (sx < 0 || sx >= (int)s->width) continue;
                        const uint8_t *sp = srow + (size_t)sx * 4u;
                        uint8_t sa = sp[3];
                        if (sa == 255u) {
                            drow[x * 4u + 0u] = sp[0];
                            drow[x * 4u + 1u] = sp[1];
                            drow[x * 4u + 2u] = sp[2];
                            drow[x * 4u + 3u] = 255u;
                        } else if (sa > 0u) {
                            unsigned inv = 255u - sa;
                            drow[x * 4u + 0u] = (uint8_t)(sp[0] + (drow[x * 4u + 0u] * inv) / 255u);
                            drow[x * 4u + 1u] = (uint8_t)(sp[1] + (drow[x * 4u + 1u] * inv) / 255u);
                            drow[x * 4u + 2u] = (uint8_t)(sp[2] + (drow[x * 4u + 2u] * inv) / 255u);
                            drow[x * 4u + 3u] = 255u;
                        }
                    }
                }
            }
            IOSurfaceUnlock(s->surface, kIOSurfaceLockReadOnly, NULL);
        }
    }
    CGImageRef out = CGBitmapContextCreateImage(cg);
    CGContextRelease(cg);
    if (cs) CGColorSpaceRelease(cs);
    if (out) {
        if (s_cached_img) CGImageRelease(s_cached_img);
        s_cached_img = CGImageRetain(out);
        s_cached_rect = reqRect;
        s_cached_time = now;
    }
    return out;
}

static void vmia_captureScreenshotWithRect(id self, SEL _cmd, CGRect rect, id config,
                                           void (^completionHandler)(id output, NSError *error)) {
    (void)self;
    (void)_cmd;
    (void)config;
    CGImageRef img = vmia_capture_virtual_rect(rect);
    VmiaScreenshotOutput *out = img ? [[VmiaScreenshotOutput alloc] initWithImage:img] : nil;
    if (img) CGImageRelease(img);
    if (completionHandler) {
        completionHandler(out, nil);
    }
}

extern CGImageRef vmia_orig_CGWindowListCreateImage(CGRect screenBounds, CGWindowListOption listOption,
                                                    CGWindowID windowID, CGWindowImageOption imageOption)
    __asm__("_CGWindowListCreateImage");

static CGImageRef vmia_CGWindowListCreateImage(CGRect screenBounds, CGWindowListOption listOption,
                                               CGWindowID windowID, CGWindowImageOption imageOption) {
    (void)listOption;
    (void)windowID;
    (void)imageOption;
    return vmia_capture_virtual_rect(screenBounds);
}

extern CFArrayRef vmia_orig_SLSHWCaptureWindowListInRect(uint32_t cid, const uint32_t *wids, uint32_t count,
                                                         uint32_t options, CGRect rect)
    __asm__("_SLSHWCaptureWindowListInRect");

static CFArrayRef vmia_SLSHWCaptureWindowListInRect(uint32_t cid, const uint32_t *wids, uint32_t count,
                                                    uint32_t options, CGRect rect) {
    (void)cid;
    (void)wids;
    (void)count;
    (void)options;
    // Pace background-thread continuous screen sampling (e.g. Digital Color Meter's _captureQueue)
    // to ~15fps so live loupe updates stay responsive while keeping idle CPU low.
    if (![NSThread isMainThread]) usleep(60000);
    CGImageRef img = vmia_capture_virtual_rect(rect);
    if (!img) return CFArrayCreate(kCFAllocatorDefault, NULL, 0, &kCFTypeArrayCallBacks);
    const void *vals[1] = {img};
    CFArrayRef arr = CFArrayCreate(kCFAllocatorDefault, vals, 1, &kCFTypeArrayCallBacks);
    CGImageRelease(img);
    return arr;
}

__attribute__((used)) static const struct { const void *replacement; const void *replacee; }
_vmia_interpose_CGWindowListCreateImage __attribute__((section("__DATA,__interpose"))) = {
    (const void *)(unsigned long)&vmia_CGWindowListCreateImage,
    (const void *)(unsigned long)&vmia_orig_CGWindowListCreateImage,
};

extern CGPoint vmia_orig_CGSCurrentInputPointerPosition(void)
    __asm__("_CGSCurrentInputPointerPosition");

static CGPoint vmia_CGSCurrentInputPointerPosition(void) {
    if (g_has_mouse_screen_pt) {
        CGFloat screenH = vmia_screen_height(nil);
        return CGPointMake(g_mouse_screen_pt.x, screenH - g_mouse_screen_pt.y);
    }
    for (int i = 0; i < VMIA_MAX_WINDOWS; ++i) {
        if (g_slots[i].window_number && g_slots[i].width > 0) {
            return CGPointMake((CGFloat)g_slots[i].screen_x + 24.0,
                               (CGFloat)g_slots[i].screen_y + 18.0);
        }
    }
    return CGPointMake(400.0, 300.0);
}

__attribute__((used)) static const struct { const void *replacement; const void *replacee; }
_vmia_interpose_SLSHWCaptureWindowListInRect __attribute__((section("__DATA,__interpose"))) = {
    (const void *)(unsigned long)&vmia_SLSHWCaptureWindowListInRect,
    (const void *)(unsigned long)&vmia_orig_SLSHWCaptureWindowListInRect,
};

extern int vmia_orig_CGSGetOnScreenWindowCount(int cid, int targetCid, int *outCount)
    __asm__("_CGSGetOnScreenWindowCount");
extern int vmia_orig_CGSGetOnScreenWindowList(int cid, int targetCid, int maxCount, uint32_t *outList, int *outCount)
    __asm__("_CGSGetOnScreenWindowList");

static int vmia_CGSGetOnScreenWindowCount(int cid, int targetCid, int *outCount) {
    (void)cid;
    (void)targetCid;
    int n = 0;
    for (int i = 0; i < VMIA_MAX_WINDOWS; ++i) {
        if (g_slots[i].window_number && g_slots[i].surface) ++n;
    }
    if (n == 0) n = 1;
    if (outCount) *outCount = n;
    return 0;
}

static int vmia_CGSGetOnScreenWindowList(int cid, int targetCid, int maxCount, uint32_t *outList, int *outCount) {
    (void)cid;
    (void)targetCid;
    int n = 0;
    for (int i = 0; i < VMIA_MAX_WINDOWS && n < maxCount; ++i) {
        if (g_slots[i].window_number && g_slots[i].surface) {
            if (outList) outList[n] = (uint32_t)g_slots[i].window_number;
            ++n;
        }
    }
    if (n == 0 && maxCount > 0) {
        if (outList) outList[0] = 1000u;
        n = 1;
    }
    if (outCount) *outCount = n;
    return 0;
}

__attribute__((used)) static const struct { const void *replacement; const void *replacee; }
_vmia_interpose_CGSCurrentInputPointerPosition __attribute__((section("__DATA,__interpose"))) = {
    (const void *)(unsigned long)&vmia_CGSCurrentInputPointerPosition,
    (const void *)(unsigned long)&vmia_orig_CGSCurrentInputPointerPosition,
};

__attribute__((used)) static const struct { const void *replacement; const void *replacee; }
_vmia_interpose_CGSGetOnScreenWindowCount __attribute__((section("__DATA,__interpose"))) = {
    (const void *)(unsigned long)&vmia_CGSGetOnScreenWindowCount,
    (const void *)(unsigned long)&vmia_orig_CGSGetOnScreenWindowCount,
};

__attribute__((used)) static const struct { const void *replacement; const void *replacee; }
_vmia_interpose_CGSGetOnScreenWindowList __attribute__((section("__DATA,__interpose"))) = {
    (const void *)(unsigned long)&vmia_CGSGetOnScreenWindowList,
    (const void *)(unsigned long)&vmia_orig_CGSGetOnScreenWindowList,
};

// ============================================================================
// 4. Bootstrap
// ============================================================================

static IMP g_orig_cgl_size = NULL;
static IMP g_orig_cgl_colorSpace = NULL;
static IMP g_orig_metal_nextDrawable = NULL;
static IMP g_orig_drawable_present = NULL;
static IMP g_orig_drawable_presentAtTime = NULL;
static IMP g_orig_drawable_presentAfterDur = NULL;

enum { VMIA_MAX_METAL_SURFS = 16, VMIA_MAX_METAL_BUFS = 16 };
typedef struct {
    const uint8_t *pixels;
    uint32_t w, h, bpr;
} VmiaMetalRtBuf;
static IOSurfaceRef g_metal_rt_surfs[VMIA_MAX_METAL_SURFS];
static uint32_t g_metal_rt_surf_count = 0;
static VmiaMetalRtBuf g_metal_rt_bufs[VMIA_MAX_METAL_BUFS];
static uint32_t g_metal_rt_buf_count = 0;
static uint64_t g_metal_overlay_last_hash = 0;
static BOOL vmia_has_metal_rt_surfs(void) { return g_metal_rt_surf_count > 0 || g_metal_rt_buf_count > 0; }

__attribute__((visibility("default")))
void vmia_compositor_note_metal_surface(IOSurfaceRef surf) {
    if (!surf) return;
    CFRetain(surf);
    dispatch_async(dispatch_get_main_queue(), ^{
        int found = -1;
        for (uint32_t k = 0; k < g_metal_rt_surf_count; ++k) {
            if (g_metal_rt_surfs[k] == surf) { found = (int)k; break; }
        }
        if (found >= 0) {
            CFRelease(surf);
            IOSurfaceRef tmp = g_metal_rt_surfs[found];
            for (int k = found; k > 0; --k) g_metal_rt_surfs[k] = g_metal_rt_surfs[k - 1];
            g_metal_rt_surfs[0] = tmp;
        } else {
            if (g_metal_rt_surf_count >= VMIA_MAX_METAL_SURFS) {
                CFRelease(g_metal_rt_surfs[VMIA_MAX_METAL_SURFS - 1]);
                g_metal_rt_surf_count = VMIA_MAX_METAL_SURFS - 1;
            }
            for (int k = (int)g_metal_rt_surf_count; k > 0; --k) g_metal_rt_surfs[k] = g_metal_rt_surfs[k - 1];
            g_metal_rt_surfs[0] = surf;
            g_metal_rt_surf_count++;
        }
        g_force_redraw = YES;
    });
}

@interface VMIACompositorBridge : NSObject
+ (void)noteMetalSurface:(id)surfObj;
+ (void)noteMetalPixels:(NSUInteger)addr width:(NSUInteger)w height:(NSUInteger)h bpr:(NSUInteger)bpr;
+ (void)forgetMetalPixels:(NSUInteger)addr;
@end
@implementation VMIACompositorBridge
+ (void)noteMetalSurface:(id)surfObj {
    if (surfObj) vmia_compositor_note_metal_surface((__bridge IOSurfaceRef)surfObj);
}
+ (void)noteMetalPixels:(NSUInteger)addr width:(NSUInteger)w height:(NSUInteger)h bpr:(NSUInteger)bpr {
    if (!addr || !w || !h || !bpr) return;
    dispatch_async(dispatch_get_main_queue(), ^{
        const uint8_t *p = (const uint8_t *)(uintptr_t)addr;
        int found = -1;
        for (uint32_t k = 0; k < g_metal_rt_buf_count; ++k) {
            if (g_metal_rt_bufs[k].pixels == p) { found = (int)k; break; }
        }
        VmiaMetalRtBuf entry = {p, (uint32_t)w, (uint32_t)h, (uint32_t)bpr};
        if (found >= 0) {
            for (int k = found; k > 0; --k) g_metal_rt_bufs[k] = g_metal_rt_bufs[k - 1];
            g_metal_rt_bufs[0] = entry;
        } else {
            if (g_metal_rt_buf_count >= VMIA_MAX_METAL_BUFS) g_metal_rt_buf_count = VMIA_MAX_METAL_BUFS - 1;
            for (int k = (int)g_metal_rt_buf_count; k > 0; --k) g_metal_rt_bufs[k] = g_metal_rt_bufs[k - 1];
            g_metal_rt_bufs[0] = entry;
            g_metal_rt_buf_count++;
        }
        g_force_redraw = YES;
    });
}
+ (void)forgetMetalPixels:(NSUInteger)addr {
    if (!addr) return;
    const uint8_t *p = (const uint8_t *)(uintptr_t)addr;
    dispatch_async(dispatch_get_main_queue(), ^{
        for (uint32_t k = 0; k < g_metal_rt_buf_count; ++k) {
            if (g_metal_rt_bufs[k].pixels == p) {
                for (uint32_t j = k; j + 1 < g_metal_rt_buf_count; ++j)
                    g_metal_rt_bufs[j] = g_metal_rt_bufs[j + 1];
                g_metal_rt_buf_count--;
                break;
            }
        }
    });
}
@end

static CALayer *vmia_find_metal_layer(CALayer *layer, Class mlCls, int depth) {
    if (!layer || !mlCls || depth > 24) return nil;
    if ([layer isKindOfClass:mlCls]) return layer;
    for (CALayer *sub in layer.sublayers) {
        CALayer *found = vmia_find_metal_layer(sub, mlCls, depth + 1);
        if (found) return found;
    }
    return nil;
}

static void vmia_register_metal_drawable(id drawable) {
    if (!drawable) return;
    SEL texSel = @selector(texture);
    if (![drawable respondsToSelector:texSel]) return;
    id<MTLTexture> dtex = ((id<MTLTexture> (*)(id, SEL))objc_msgSend)(drawable, texSel);
    if (!dtex || ![dtex respondsToSelector:@selector(iosurface)]) return;
    IOSurfaceRef surf = [dtex iosurface];
    if (surf) vmia_compositor_note_metal_surface(surf);
}

static void vmia_blit_raw_to_slot(const uint8_t *sbase, size_t sw, size_t sh, size_t sbpr,
                                  CALayer *mlayer, CALayer *rootLayer, VmiaWindowSlot *slot,
                                  CGFloat lw, CGFloat lh, uint32_t pw, uint32_t ph, BOOL dstLocked) {
    uint64_t hv = vmia_hash_sample(sbase, (uint32_t)sbpr, (uint32_t)sw, (uint32_t)sh);
    if (!dstLocked && hv == g_metal_overlay_last_hash) return;
    g_metal_overlay_last_hash = hv;
    BOOL needUnlockDst = NO;
    if (!dstLocked) {
        if (IOSurfaceLock(slot->surface, 0, NULL) != kIOReturnSuccess) return;
        needUnlockDst = YES;
    }
    size_t dbpr = IOSurfaceGetBytesPerRow(slot->surface);
    uint8_t *dbase = (uint8_t *)IOSurfaceGetBaseAddress(slot->surface);
    CGRect r = [mlayer convertRect:mlayer.bounds toLayer:rootLayer];
    CGFloat sx = (CGFloat)pw / lw;
    CGFloat sy = (CGFloat)ph / lh;
    int dx0 = (int)llround(r.origin.x * sx);
    int dy0 = (int)llround((lh - (r.origin.y + r.size.height)) * sy);
    int dw = (int)llround(r.size.width * sx);
    int dh = (int)llround(r.size.height * sy);
    if (dbase && dbpr >= (size_t)pw * 4 && dw > 0 && dh > 0) {
        int min_y = (!slot->is_borderless && !slot->is_popup) ? (int)llround(28.0 * sy) : 0;
        int cx0 = dx0 < 0 ? 0 : dx0;
        int cy0 = dy0 < min_y ? min_y : dy0;
        int cx1 = (dx0 + dw) > (int)pw ? (int)pw : (dx0 + dw);
        int cy1 = (dy0 + dh) > (int)ph ? (int)ph : (dy0 + dh);
        for (int y = cy0; y < cy1; ++y) {
            size_t src_y = (size_t)((int64_t)(y - dy0) * (int64_t)sh / (int64_t)dh);
            if (src_y >= sh) src_y = sh - 1;
            const uint32_t *srow = (const uint32_t *)(sbase + src_y * sbpr);
            uint32_t *drow = (uint32_t *)(dbase + (size_t)y * dbpr);
            for (int x = cx0; x < cx1; ++x) {
                uint32_t dst_a = drow[x] >> 24;
                if (dst_a == 0u) continue;
                size_t src_x = (size_t)((int64_t)(x - dx0) * (int64_t)sw / (int64_t)dw);
                if (src_x >= sw) src_x = sw - 1;
                drow[x] = (srow[src_x] & 0x00FFFFFFu) | (dst_a << 24);
            }
        }
    }
    if (needUnlockDst) {
        ++slot->rendered_frames;
        IOSurfaceUnlock(slot->surface, 0, NULL);
    }
}

static int vmia_buf_has_rgb(const uint8_t *base, size_t w, size_t h, size_t bpr) {
    if (!base || !w || !h || bpr < w * 4) return 0;
    size_t sy_step = h > 16 ? h / 16 : 1;
    size_t sx_step = w > 16 ? w / 16 : 1;
    for (size_t yy = 0; yy < h; yy += sy_step) {
        const uint32_t *row = (const uint32_t *)(base + yy * bpr);
        for (size_t xx = 0; xx < w; xx += sx_step) {
            if ((row[xx] & 0x00FFFFFFu) != 0u) return 1;
        }
    }
    return 0;
}

static void vmia_blit_metal_layers(CALayer *rootLayer, VmiaWindowSlot *slot,
                                   CGFloat lw, CGFloat lh, uint32_t pw, uint32_t ph, BOOL dstLocked) {
    if (!rootLayer || !slot || !slot->surface || !vmia_has_metal_rt_surfs() ||
        lw <= 0.0 || lh <= 0.0 || pw == 0 || ph == 0) return;
    Class mlCls = NSClassFromString(@"CAMetalLayer");
    CALayer *mlayer = vmia_find_metal_layer(rootLayer, mlCls, 0);
    if (!mlayer) return;
    CGSize dsz = CGSizeZero;
    if ([mlayer respondsToSelector:@selector(drawableSize)]) {
        dsz = ((CGSize (*)(id, SEL))objc_msgSend)(mlayer, @selector(drawableSize));
    }
    // 1. Prefer IOSurface-backed CAMetalLayer drawables.
    for (uint32_t si = 0; si < g_metal_rt_surf_count; ++si) {
        IOSurfaceRef srcSurf = g_metal_rt_surfs[si];
        if (!srcSurf || srcSurf == slot->surface) continue;
        size_t sw = IOSurfaceGetWidth(srcSurf);
        size_t sh = IOSurfaceGetHeight(srcSurf);
        if (sw < 32 || sh < 32) continue;
        size_t sbpr = IOSurfaceGetBytesPerRow(srcSurf);
        const uint8_t *sbase = (const uint8_t *)IOSurfaceGetBaseAddress(srcSurf);
        if (vmia_buf_has_rgb(sbase, sw, sh, sbpr)) {
            vmia_blit_raw_to_slot(sbase, sw, sh, sbpr, mlayer, rootLayer, slot, lw, lh, pw, ph, dstLocked);
            return;
        }
    }
    // 2. Fallback: offscreen render-target textures matching CAMetalLayer.drawableSize.
    for (uint32_t bi = 0; bi < g_metal_rt_buf_count; ++bi) {
        const VmiaMetalRtBuf *b = &g_metal_rt_bufs[bi];
        if (!b->pixels || b->w < 32 || b->h < 32) continue;
        if (dsz.width > 0 && dsz.height > 0 &&
            (labs((long)b->w - (long)dsz.width) > 2 || labs((long)b->h - (long)dsz.height) > 2)) {
            continue;
        }
        if (vmia_buf_has_rgb(b->pixels, b->w, b->h, b->bpr)) {
            vmia_blit_raw_to_slot(b->pixels, b->w, b->h, b->bpr, mlayer, rootLayer, slot, lw, lh, pw, ph, dstLocked);
            return;
        }
    }
}

static void vmia_drawable_present(id self, SEL _cmd) {
    vmia_register_metal_drawable(self);
    if (g_orig_drawable_present) ((void (*)(id, SEL))g_orig_drawable_present)(self, _cmd);
}

static void vmia_drawable_presentAtTime(id self, SEL _cmd, CFTimeInterval t) {
    vmia_register_metal_drawable(self);
    if (g_orig_drawable_presentAtTime) ((void (*)(id, SEL, CFTimeInterval))g_orig_drawable_presentAtTime)(self, _cmd, t);
}

static void vmia_drawable_presentAfterDur(id self, SEL _cmd, CFTimeInterval d) {
    vmia_register_metal_drawable(self);
    if (g_orig_drawable_presentAfterDur) ((void (*)(id, SEL, CFTimeInterval))g_orig_drawable_presentAfterDur)(self, _cmd, d);
}

static id vmia_metal_nextDrawable(id self, SEL _cmd) {
    id dr = g_orig_metal_nextDrawable ? ((id (*)(id, SEL))g_orig_metal_nextDrawable)(self, _cmd) : nil;
    if (dr) {
        static dispatch_once_t once;
        dispatch_once(&once, ^{
            Class dc = object_getClass(dr);
            Method m;
            if ((m = class_getInstanceMethod(dc, @selector(present))))
                g_orig_drawable_present = method_setImplementation(m, (IMP)vmia_drawable_present);
            if ((m = class_getInstanceMethod(dc, @selector(presentAtTime:))))
                g_orig_drawable_presentAtTime = method_setImplementation(m, (IMP)vmia_drawable_presentAtTime);
            if ((m = class_getInstanceMethod(dc, @selector(presentAfterMinimumDuration:))))
                g_orig_drawable_presentAfterDur = method_setImplementation(m, (IMP)vmia_drawable_presentAfterDur);
        });
        vmia_register_metal_drawable(dr);
    }
    return dr;
}

static CGSize vmia_cgl_size(id self, SEL _cmd) {
    if (g_orig_cgl_size) {
        @try {
            return ((CGSize (*)(id, SEL))g_orig_cgl_size)(self, _cmd);
        } @catch (NSException *ex) {
            (void)ex;
        }
    }
    return CGSizeMake(1, 1);
}

static CGColorSpaceRef vmia_cgl_colorSpace(id self, SEL _cmd) {
    if (g_orig_cgl_colorSpace) {
        @try {
            return ((CGColorSpaceRef (*)(id, SEL))g_orig_cgl_colorSpace)(self, _cmd);
        } @catch (NSException *ex) {
            (void)ex;
        }
    }
    static CGColorSpaceRef srgb = NULL;
    if (!srgb) srgb = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
    return srgb;
}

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
    Class scCls = NSClassFromString(@"SCScreenshotManager");
    if (scCls && (m = class_getClassMethod(scCls, NSSelectorFromString(@"captureScreenshotWithRect:configuration:completionHandler:"))))
        method_setImplementation(m, (IMP)vmia_captureScreenshotWithRect);
    Class cglCls = NSClassFromString(@"NSCGLSurface");
    if (cglCls) {
        if ((m = class_getInstanceMethod(cglCls, @selector(size))))
            g_orig_cgl_size = method_setImplementation(m, (IMP)vmia_cgl_size);
        if ((m = class_getInstanceMethod(cglCls, @selector(colorSpace))))
            g_orig_cgl_colorSpace = method_setImplementation(m, (IMP)vmia_cgl_colorSpace);
    }
    Class mlCls = NSClassFromString(@"CAMetalLayer");
    if (mlCls && (m = class_getInstanceMethod(mlCls, @selector(nextDrawable))))
        g_orig_metal_nextDrawable = method_setImplementation(m, (IMP)vmia_metal_nextDrawable);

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
