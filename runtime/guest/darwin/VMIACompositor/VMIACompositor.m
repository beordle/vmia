// VMIACompositor.m — Window-level compositor bridge for unmodified macOS AppKit/SwiftUI apps
// running under VMIA's cross-platform virtual WindowServer (macOS, Linux ARM64, Windows, Wasm).
//
// Injected via DYLD_INSERT_LIBRARIES when running in virtual-desktop mode:
// - Prefers GPU CARenderer (via VMIAMetal) when VMIA_COMPOSITOR_GPU=1 and a hardware Metal
//   backend is present.
// - Automatically falls back to portable CoreGraphics CPU rasterization (CALayer.renderInContext:
//   / NSView.displayRectIgnoringOpacity:inContext:), requiring zero Metal shader compilation so
//   real macOS apps render pixel-perfectly even inside headless Linux ARM64 containers.
// - Each visible NSWindow renders into its own BGRA IOSurfaceRef; IOSurfaceUnlock() notifies
//   VMIA's core/task/darwin_surface.c -> darwin_windowserver -> HostDisplayHal live.

#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#import <IOSurface/IOSurface.h>
#import <Metal/Metal.h>
#import <QuartzCore/QuartzCore.h>
#import <objc/message.h>
#import <objc/runtime.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VMIA_COMP_MAX_WINDOWS = 32 };

typedef struct {
    NSInteger window_number;
    NSInteger popup_parent;
    int32_t popup_x;
    int32_t popup_y;
    BOOL is_popup;
    IOSurfaceRef surface;
    uint32_t width;
    uint32_t height;
    uint32_t bpr;
    uint64_t last_hash;
    int rendered_frames;
    id<MTLTexture> mtl_tex;
    CARenderer *ca_renderer;
    CALayer *ca_wrapper;
} VmiaCompWindow;

static VmiaCompWindow g_windows[VMIA_COMP_MAX_WINDOWS];
static BOOL g_started = NO;
static BOOL g_in_tick = NO;
static BOOL g_tick_scheduled = NO;
static BOOL g_force_redraw = NO;
static BOOL g_use_gpu = NO;
static id<MTLDevice> g_mtl_device = nil;
static id<MTLCommandQueue> g_mtl_queue = nil;
static NSTimer *g_ns_timer = nil;
static IMP g_orig_orderWindow = NULL;
static IMP g_orig_sendEvent = NULL;
static IMP g_orig_nextEvent = NULL;
static BOOL g_did_activate = NO;
static BOOL g_app_focused = YES;
static NSPoint g_mouse_screen_pt = {0.0, 0.0};
static BOOL g_has_mouse_screen_pt = NO;
static NSUInteger g_pressed_mouse_buttons = 0;
static IMP g_orig_mouseLocation = NULL;
static IMP g_orig_pressedMouseButtons = NULL;

static NSPoint vmia_mouseLocation(id self, SEL _cmd) {
    if (g_has_mouse_screen_pt) return g_mouse_screen_pt;
    if (g_orig_mouseLocation) return ((NSPoint (*)(id, SEL))g_orig_mouseLocation)(self, _cmd);
    return NSZeroPoint;
}

static NSUInteger vmia_pressedMouseButtons(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
    return g_pressed_mouse_buttons;
}

static NSInteger vmia_windowNumberAtPoint(id self, SEL _cmd, NSPoint point, NSInteger belowWin) {
    (void)self;
    (void)_cmd;
    if (NSApp) {
        NSWindow *belowRef = (belowWin > 0) ? [NSApp windowWithWindowNumber:belowWin] : nil;
        if (belowWin > 0 && !belowRef) return 0;
        NSWindow *best = nil;
        for (NSWindow *w in [NSApp windows]) {
            if (!w || !w.isVisible || w.alphaValue < 0.05) continue;
            if (!NSPointInRect(point, w.frame)) continue;
            if (belowRef) {
                // Strictly below belowRef in Z-order (prevents 1001 <-> 1000 infinite loop).
                if (w.level > belowRef.level) continue;
                if (w.level == belowRef.level && w.windowNumber >= belowWin) continue;
            }
            if (!best || w.level > best.level ||
                (w.level == best.level && w.windowNumber > best.windowNumber)) {
                best = w;
            }
        }
        if (best) return best.windowNumber;
    }
    return 0;
}

static BOOL vmia_isActive(id self, SEL _cmd) {
    (void)self;
    (void)_cmd;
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

static void vmia_compositor_tick(void);

static void vmia_schedule_tick(BOOL force_redraw) {
    if (force_redraw) g_force_redraw = YES;
    if (g_tick_scheduled) return;
    g_tick_scheduled = YES;
    dispatch_async(dispatch_get_main_queue(), ^{
        g_tick_scheduled = NO;
        vmia_compositor_tick();
    });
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

static BOOL g_log = NO;

static uint64_t hash_sample(const uint8_t *buf, uint32_t bpr, uint32_t w, uint32_t h) {
    uint64_t hash = 14695981039346656037ULL;
    uint32_t step_y = h > 64 ? h / 64 : 1;
    uint32_t step_x = w > 64 ? w / 64 : 1;
    for (uint32_t y = 0; y < h; y += step_y) {
        const uint8_t *row = buf + (size_t)y * bpr;
        for (uint32_t x = 0; x < w; x += step_x) {
            uint32_t px = 0;
            memcpy(&px, row + (size_t)x * 4u, 4u);
            hash ^= px;
            hash *= 1099511628211ULL;
        }
    }
    return hash;
}

static void release_slot(VmiaCompWindow *slot) {
    slot->ca_renderer = nil;
    slot->ca_wrapper = nil;
    slot->mtl_tex = nil;
    if (slot->surface) {
        CFRelease(slot->surface);
        slot->surface = NULL;
    }
    slot->window_number = 0;
    slot->popup_parent = 0;
    slot->popup_x = 0;
    slot->popup_y = 0;
    slot->is_popup = NO;
    slot->width = 0;
    slot->height = 0;
    slot->bpr = 0;
    slot->last_hash = 0;
    slot->rendered_frames = 0;
}

static VmiaCompWindow *find_or_alloc_slot(NSInteger win_num) {
    for (int i = 0; i < VMIA_COMP_MAX_WINDOWS; ++i) {
        if (g_windows[i].surface && g_windows[i].window_number == win_num) return &g_windows[i];
    }
    for (int i = 0; i < VMIA_COMP_MAX_WINDOWS; ++i) {
        if (!g_windows[i].surface) {
            release_slot(&g_windows[i]);
            g_windows[i].window_number = win_num;
            return &g_windows[i];
        }
    }
    return NULL;
}

static BOOL ensure_surface(VmiaCompWindow *slot, uint32_t w, uint32_t h,
                           BOOL is_popup, NSInteger popup_parent, int32_t popup_x, int32_t popup_y) {
    if (slot->surface && slot->width == w && slot->height == h &&
        slot->is_popup == is_popup && slot->popup_parent == popup_parent &&
        slot->popup_x == popup_x && slot->popup_y == popup_y) {
        return YES;
    }
    uint32_t bpr = (w * 4u + 63u) & ~63u;
    NSMutableDictionary *props = [NSMutableDictionary dictionaryWithDictionary:@{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfaceBytesPerRow: @(bpr),
        (id)kIOSurfaceAllocSize: @((uint64_t)bpr * (uint64_t)h),
        (id)kIOSurfacePixelFormat: @(0x42475241u), // 'BGRA'
        @"VMIAWindowID": @((uint32_t)slot->window_number),
    }];
    if (is_popup && popup_parent > 0) {
        props[@"VMIAPopupParent"] = @((uint32_t)popup_parent);
        props[@"VMIAPopupX"] = @(popup_x);
        props[@"VMIAPopupY"] = @(popup_y);
    }
    // Create the new surface BEFORE releasing the old one so kernel_darwin_surface_drop()
    // sees the replacement surface for the same window_id and keeps the host window alive on resize.
    IOSurfaceRef newSurf = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!newSurf) {
        if (g_log) fprintf(stderr, "[VMIACompositor] IOSurfaceCreate FAILED %ux%u bpr=%u\n", w, h, bpr);
        return NO;
    }
    slot->ca_renderer = nil;
    slot->ca_wrapper = nil;
    slot->mtl_tex = nil;
    if (slot->surface) {
        CFRelease(slot->surface);
    }
    slot->surface = newSurf;
    if (g_log) {
        fprintf(stderr, "[VMIACompositor] IOSurfaceCreate OK wid=%ld %ux%u bpr=%u id=%u popup=%d\n",
                (long)slot->window_number, w, h, (uint32_t)IOSurfaceGetBytesPerRow(slot->surface),
                (unsigned)IOSurfaceGetID(slot->surface), (int)is_popup);
    }
    slot->is_popup = is_popup;
    slot->popup_parent = popup_parent;
    slot->popup_x = popup_x;
    slot->popup_y = popup_y;
    slot->width = w;
    slot->height = h;
    slot->bpr = (uint32_t)IOSurfaceGetBytesPerRow(slot->surface);
    slot->last_hash = 0;
    slot->rendered_frames = 0;
    return YES;
}

static BOOL render_window_gpu(CALayer *rootLayer, VmiaCompWindow *slot,
                              CGFloat lw, CGFloat lh, uint32_t pw, uint32_t ph) {
    if (!g_use_gpu || !g_mtl_device || !g_mtl_queue || !rootLayer) return NO;
    @try {
        if (!slot->ca_renderer || !slot->mtl_tex) {
            Class caRendererCls = NSClassFromString(@"CARenderer");
            if (!caRendererCls || ![caRendererCls respondsToSelector:@selector(rendererWithMTLTexture:options:)])
                return NO;
            MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                          width:pw
                                                                                         height:ph
                                                                                      mipmapped:NO];
            td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead | MTLTextureUsageShaderWrite;
            td.storageMode = MTLStorageModeShared;
            id<MTLTexture> tex = [g_mtl_device newTextureWithDescriptor:td iosurface:slot->surface plane:0];
            if (!tex) {
                if (g_log) fprintf(stderr, "[VMIACompositor] GPU newTextureWithDescriptor:iosurface failed\n");
                return NO;
            }
            CGColorSpaceRef cs = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
            NSMutableDictionary *opts = [NSMutableDictionary dictionary];
            if (cs) {
                opts[kCARendererColorSpace] = (__bridge id)cs;
                CGColorSpaceRelease(cs);
            }
            opts[kCARendererMetalCommandQueue] = g_mtl_queue;
            CARenderer *renderer = [caRendererCls rendererWithMTLTexture:tex options:opts];
            if (!renderer) {
                if (g_log) fprintf(stderr, "[VMIACompositor] GPU rendererWithMTLTexture failed\n");
                return NO;
            }
            slot->mtl_tex = tex;
            slot->ca_renderer = renderer;
            if (g_log) fprintf(stderr, "[VMIACompositor] GPU CARenderer created dev=%s %ux%u (%.0fx%.0f)\n",
                               g_mtl_device.name.UTF8String ?: "?", pw, ph, lw, lh);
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
        if (rootLayer.superlayer != wrap) {
            [wrap addSublayer:rootLayer];
        }
        [CATransaction commit];
        renderer.bounds = CGRectMake(0, 0, (CGFloat)pw, (CGFloat)ph);
        if (renderer.layer != wrap) {
            renderer.layer = wrap;
        }
        [CATransaction flush];
        CFTimeInterval now = CACurrentMediaTime();
        [renderer beginFrameAtTime:now timeStamp:NULL];
        BOOL needFull = (slot->rendered_frames < 3 || g_force_redraw);
        if (needFull) {
            [renderer addUpdateRect:renderer.bounds];
        }
        CGRect dirty = renderer.updateBounds;
        if (CGRectIsEmpty(dirty) && !needFull) {
            [renderer endFrame];
            return YES;
        }
        [renderer render];
        [renderer endFrame];
        id<MTLCommandBuffer> syncCb = [g_mtl_queue commandBuffer];
        [syncCb commit];
        [syncCb waitUntilCompleted];
        if (IOSurfaceLock(slot->surface, 0, NULL) == kIOReturnSuccess) {
            if (g_log && slot->rendered_frames < 3) {
                const uint32_t *px = (const uint32_t *)IOSurfaceGetBaseAddress(slot->surface);
                uint32_t bpr = (uint32_t)IOSurfaceGetBytesPerRow(slot->surface);
                uint32_t mid = px ? px[(ph / 2) * (bpr / 4) + (pw / 2)] : 0;
                uint32_t c00 = px ? px[0] : 0;
                fprintf(stderr, "[VMIACompositor] GPU frame=%d mid=0x%08x c00=0x%08x\n",
                        slot->rendered_frames, mid, c00);
            }
            ++slot->rendered_frames;
            IOSurfaceUnlock(slot->surface, 0, NULL);
        }
        return YES;
    } @catch (NSException *ex) {
        if (g_log) fprintf(stderr, "[VMIACompositor] GPU exception: %s\n", ex.reason.UTF8String ?: "?");
        return NO;
    }
}

static void draw_tinted_image(CGContextRef cg, CGRect rect, id contents) {
    if (!contents) return;
    SEL imgSel = NSSelectorFromString(@"image");
    SEL tintSel = NSSelectorFromString(@"tint");
    if (![contents respondsToSelector:imgSel]) return;
    CGImageRef img = ((CGImageRef (*)(id, SEL))objc_msgSend)(contents, imgSel);
    if (!img) return;
    CGColorRef tint = NULL;
    if ([contents respondsToSelector:tintSel]) {
        tint = ((CGColorRef (*)(id, SEL))objc_msgSend)(contents, tintSel);
    }
    CGContextSaveGState(cg);
    if (tint) {
        CGContextClipToMask(cg, rect, img);
        CGContextSetFillColorWithColor(cg, tint);
        CGContextFillRect(cg, rect);
    } else {
        CGContextDrawImage(cg, rect, img);
    }
    CGContextRestoreGState(cg);
}

static float clamp01(float v) {
    return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static BOOL eval_layer_color_matrix(CALayer *l, float br, float bg, float bb,
                                    float *or_, float *og, float *ob, float *oa) {
    for (id flt in l.filters) {
        NSValue *val = nil;
        @try {
            val = [flt valueForKey:@"inputColorMatrix"];
        } @catch (NSException *ex) {
            (void)ex;
        }
        if (val && [val isKindOfClass:[NSValue class]]) {
            NSUInteger sz = 0;
            NSGetSizeAndAlignment([val objCType], &sz, NULL);
            if (sz >= 20 * sizeof(float)) {
                float m[20] = {0};
                [val getValue:m];
                float r = m[0] * br + m[1] * bg + m[2] * bb + m[3] * 1.0f + m[4];
                float g = m[5] * br + m[6] * bg + m[7] * bb + m[8] * 1.0f + m[9];
                float b = m[10] * br + m[11] * bg + m[12] * bb + m[13] * 1.0f + m[14];
                float a = m[15] * br + m[16] * bg + m[17] * bb + m[18] * 1.0f + m[19];
                *or_ = clamp01(r);
                *og = clamp01(g);
                *ob = clamp01(b);
                *oa = clamp01(a);
                return YES;
            }
        }
    }
    return NO;
}

static void find_window_backdrop(CALayer *l, CGFloat *r, CGFloat *g, CGFloat *b, BOOL *found) {
    if (!l || *found || l.hidden) return;
    const char *cn = object_getClassName(l);
    if (l.backgroundColor && strstr(cn, "CUIWindowFrameLayer")) {
        CGColorSpaceRef srgbSpace = CGColorSpaceCreateWithName(kCGColorSpaceSRGB);
        CGColorRef srgb = srgbSpace
            ? CGColorCreateCopyByMatchingToColorSpace(srgbSpace, kCGRenderingIntentDefault, l.backgroundColor, NULL)
            : NULL;
        if (srgbSpace) CGColorSpaceRelease(srgbSpace);
        CGColorRef use = srgb ? srgb : l.backgroundColor;
        const CGFloat *c = CGColorGetComponents(use);
        size_t n = CGColorGetNumberOfComponents(use);
        if (n >= 4 && c[3] > 0.5) {
            *r = c[0]; *g = c[1]; *b = c[2]; *found = YES;
        } else if (n == 2 && c[1] > 0.5) {
            *r = c[0]; *g = c[0]; *b = c[0]; *found = YES;
        }
        if (srgb) CGColorRelease(srgb);
        return;
    }
    for (CALayer *sub in l.sublayers) {
        find_window_backdrop(sub, r, g, b, found);
        if (*found) return;
    }
}

// Walks the CALayer tree directly so SwiftUI / macOS 26 Tahoe elements skipped by
// CALayer -renderInContext: (zero-size non-masking container layers, CATintedImage text/symbols,
// CASDFElementLayer Liquid Glass backdrops with vibrantColorMatrix colors, SwiftUI.ImageLayer
// icons, and nested CAShapeLayer icons) render accurately in pure CPU mode.
static void render_swiftui_overlay(CALayer *l, CALayer *rootLayer, CGContextRef cg,
                                   CGFloat parentAlpha, int pass,
                                   float bgR, float bgG, float bgB,
                                   BOOL hasTint, float tr, float tg, float tb, float ta) {
    if (!l || l.hidden) return;
    CGFloat alpha = parentAlpha * l.opacity;
    if (alpha <= 0.001) return;
    const char *cn = object_getClassName(l);

    float nr = tr, ng = tg, nb = tb, na = ta;
    BOOL nHasTint = hasTint;
    if (pass == 0 && l.filters.count > 0) {
        float mr = 0, mg = 0, mb = 0, ma = 0;
        if (eval_layer_color_matrix(l, bgR, bgG, bgB, &mr, &mg, &mb, &ma)) {
            nr = mr; ng = mg; nb = mb; na = ma;
            nHasTint = YES;
        }
    }

    if (pass == 0 && strstr(cn, "CASDFElementLayer")) {
        // Only draw CASDFElementLayer with an explicit vibrantColorMatrix (so the base
        // glassBackground SDF mask doesn't overwrite/obscure the tinted group layers,
        // while standalone glass elements without a color matrix get a subtle translucent fill).
        CGRect r = [l convertRect:l.bounds toLayer:rootLayer];
        if (r.size.width >= 8.0 && r.size.height >= 8.0) {
            CGFloat rad = l.cornerRadius;
            if (rad <= 0.0) rad = (r.size.width < r.size.height ? r.size.width : r.size.height) * 0.5;
            if (rad > r.size.width * 0.5) rad = r.size.width * 0.5;
            if (rad > r.size.height * 0.5) rad = r.size.height * 0.5;
            CGPathRef p = CGPathCreateWithRoundedRect(r, rad, rad, NULL);
            if (p) {
                CGContextSaveGState(cg);
                CGContextSetAlpha(cg, alpha);
                CGContextAddPath(cg, p);
                if (nHasTint) {
                    CGContextSetRGBFillColor(cg, nr, ng, nb, na > 0.05f ? na : 0.92f);
                } else if (l.backgroundColor) {
                    CGContextSetFillColorWithColor(cg, l.backgroundColor);
                } else {
                    // Subtle dark/light glass pill (e.g. top toolbar buttons) without washing out icons.
                    if (bgR < 0.5f) {
                        CGContextSetRGBFillColor(cg, 0.14f, 0.15f, 0.17f, 0.90f);
                    } else {
                        CGContextSetRGBFillColor(cg, 0.92f, 0.92f, 0.94f, 0.90f);
                    }
                }
                CGContextFillPath(cg);
                CGContextAddPath(cg, p);
                CGContextSetRGBStrokeColor(cg, 1.0, 1.0, 1.0, 0.16);
                CGContextSetLineWidth(cg, 1.0);
                CGContextStrokePath(cg);
                CGContextRestoreGState(cg);
                CGPathRelease(p);
            }
        }
    } else if (pass == 1) {
        id c = l.contents;
        id del = l.delegate;
        int is_swiftui = (strstr(cn, "SwiftUI") != NULL) ||
                         (del && strstr(object_getClassName(del), "SwiftUI") != NULL);
        if (c && is_swiftui && !strcmp(object_getClassName(c), "CATintedImage")) {
            CGRect r = [l convertRect:l.bounds toLayer:rootLayer];
            if (r.size.width > 0.5 && r.size.height > 0.5) {
                CGContextSaveGState(cg);
                CGContextSetAlpha(cg, alpha);
                draw_tinted_image(cg, r, c);
                CGContextRestoreGState(cg);
            }
        } else if (c && is_swiftui && !l.compositingFilter &&
                   CFGetTypeID((__bridge CFTypeRef)c) == CGImageGetTypeID()) {
            CGRect r = [l convertRect:l.bounds toLayer:rootLayer];
            if (r.size.width > 0.5 && r.size.height > 0.5) {
                id mult = nil;
                @try { mult = [l valueForKey:@"contentsMultiplyColor"]; } @catch (NSException *ex) { (void)ex; }
                CGContextSaveGState(cg);
                CGContextSetAlpha(cg, alpha);
                if (mult && CFGetTypeID((__bridge CFTypeRef)mult) == CGColorGetTypeID()) {
                    CGContextClipToMask(cg, r, (__bridge CGImageRef)c);
                    CGContextSetFillColorWithColor(cg, (__bridge CGColorRef)mult);
                    CGContextFillRect(cg, r);
                } else {
                    CGContextDrawImage(cg, r, (__bridge CGImageRef)c);
                }
                CGContextRestoreGState(cg);
            }
        } else if (c && is_swiftui && CFGetTypeID((__bridge CFTypeRef)c) == IOSurfaceGetTypeID()) {
            CGRect r = [l convertRect:l.bounds toLayer:rootLayer];
            IOSurfaceRef surf = (__bridge IOSurfaceRef)c;
            if (r.size.width > 0.5 && r.size.height > 0.5 &&
                IOSurfaceLock(surf, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess) {
                size_t sw = IOSurfaceGetWidth(surf), sh = IOSurfaceGetHeight(surf);
                size_t sbpr = IOSurfaceGetBytesPerRow(surf);
                void *sbase = IOSurfaceGetBaseAddress(surf);
                if (sbase && sw > 0 && sh > 0) {
                    CGColorSpaceRef scs = CGColorSpaceCreateDeviceRGB();
                    CGDataProviderRef prov = CGDataProviderCreateWithData(NULL, sbase, sbpr * sh, NULL);
                    CGImageRef simg = CGImageCreate(
                        sw, sh, 8, 32, sbpr, scs,
                        (CGBitmapInfo)kCGBitmapByteOrder32Little | (CGBitmapInfo)kCGImageAlphaPremultipliedFirst,
                        prov, NULL, true, kCGRenderingIntentDefault);
                    if (simg) {
                        CGContextSaveGState(cg);
                        CGContextSetAlpha(cg, alpha);
                        CGContextDrawImage(cg, r, simg);
                        CGContextRestoreGState(cg);
                        CGImageRelease(simg);
                    }
                    CGDataProviderRelease(prov);
                    CGColorSpaceRelease(scs);
                }
                IOSurfaceUnlock(surf, kIOSurfaceLockReadOnly, NULL);
            }
        } else if (c && is_swiftui) {
            // CABackingStore or other CoreAnimation-backed leaf layer (e.g. 2x Retina CGDrawingLayer
            // under a 0x0 SwiftUI container that rootLayer -renderInContext: skipped).
            CGRect r = [l convertRect:l.bounds toLayer:rootLayer];
            if (r.size.width > 0.5 && r.size.height > 0.5) {
                CGContextSaveGState(cg);
                CGContextSetAlpha(cg, alpha);
                CGPoint p0 = [l convertPoint:CGPointMake(0, 0) toLayer:rootLayer];
                CGPoint px = [l convertPoint:CGPointMake(1, 0) toLayer:rootLayer];
                CGPoint py = [l convertPoint:CGPointMake(0, 1) toLayer:rootLayer];
                CGAffineTransform t = CGAffineTransformMake(px.x - p0.x, px.y - p0.y,
                                                            py.x - p0.x, py.y - p0.y,
                                                            p0.x, p0.y);
                CGContextConcatCTM(cg, t);
                @try {
                    [l renderInContext:cg];
                } @catch (NSException *ex) {
                    (void)ex;
                }
                CGContextRestoreGState(cg);
            }
        } else if ([l isKindOfClass:[CAShapeLayer class]]) {
            CAShapeLayer *sl = (CAShapeLayer *)l;
            if (sl.path) {
                CGRect r = [l convertRect:l.bounds toLayer:rootLayer];
                if (r.size.width > 0.5 && r.size.height > 0.5) {
                    CGContextSaveGState(cg);
                    CGContextSetAlpha(cg, alpha);
                    CGPoint p0 = [l convertPoint:CGPointMake(0, 0) toLayer:rootLayer];
                    CGPoint px = [l convertPoint:CGPointMake(1, 0) toLayer:rootLayer];
                    CGPoint py = [l convertPoint:CGPointMake(0, 1) toLayer:rootLayer];
                    CGAffineTransform t = CGAffineTransformMake(px.x - p0.x, px.y - p0.y,
                                                                py.x - p0.x, py.y - p0.y,
                                                                p0.x, p0.y);
                    CGContextConcatCTM(cg, t);
                    if (sl.fillColor) {
                        CGContextAddPath(cg, sl.path);
                        CGContextSetFillColorWithColor(cg, sl.fillColor);
                        if ([sl.fillRule isEqualToString:kCAFillRuleEvenOdd])
                            CGContextEOFillPath(cg);
                        else
                            CGContextFillPath(cg);
                    }
                    if (sl.strokeColor && sl.lineWidth > 0.0) {
                        CGContextAddPath(cg, sl.path);
                        CGContextSetStrokeColorWithColor(cg, sl.strokeColor);
                        CGContextSetLineWidth(cg, sl.lineWidth);
                        CGContextStrokePath(cg);
                    }
                    CGContextRestoreGState(cg);
                }
            }
        }
    }
    for (CALayer *sub in l.sublayers) {
        render_swiftui_overlay(sub, rootLayer, cg, alpha, pass, bgR, bgG, bgB, nHasTint, nr, ng, nb, na);
    }
}

static void render_window_cpu(NSWindow *win, NSView *rootView, VmiaCompWindow *slot,
                              CGFloat lw, CGFloat lh, uint32_t pw, uint32_t ph) {
    kern_return_t lkr = IOSurfaceLock(slot->surface, 0, NULL);
    if (lkr != kIOReturnSuccess) {
        if (g_log) fprintf(stderr, "[VMIACompositor] IOSurfaceLock FAILED kr=0x%x\n", lkr);
        return;
    }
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

        CGFloat sx = lw > 0 ? (CGFloat)pw / lw : 1.0;
        CGFloat sy = lh > 0 ? (CGFloat)ph / lh : 1.0;
        CGContextSaveGState(cg);
        CGContextScaleCTM(cg, sx, sy);

        // Clip to macOS 26 Tahoe rounded window contour so pixels outside the rounded corners
        // remain 100% transparent (alpha=0) for seamless borderless presentation on any host.
        CGFloat winRadius = 26.0;
        if (lw < 96.0 || lh < 96.0) winRadius = 12.0;
        if (lw < 64.0 || lh < 64.0) winRadius = 0.0;
        CGPathRef clipPath = winRadius > 0.0
            ? CGPathCreateWithRoundedRect(CGRectMake(0, 0, lw, lh), winRadius, winRadius, NULL)
            : NULL;
        if (clipPath) {
            CGContextAddPath(cg, clipPath);
            CGContextClip(cg);
        }

        // Fill window background inside the rounded contour (prefer CUIWindowFrameLayer backdrop).
        CGFloat bgR = 0.94, bgG = 0.94, bgB = 0.94, bgA = 1.0;
        BOOL foundBackdrop = NO;
        if (rootView.layer) find_window_backdrop(rootView.layer, &bgR, &bgG, &bgB, &foundBackdrop);
        if (!foundBackdrop) {
            NSColor *bg = [win.backgroundColor colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
            if (bg) [bg getRed:&bgR green:&bgG blue:&bgB alpha:&bgA];
            if (bgA < 0.05) { bgR = 0.94; bgG = 0.94; bgB = 0.94; bgA = 1.0; }
        }
        CGContextSetRGBFillColor(cg, bgR, bgG, bgB, bgA);
        CGContextFillRect(cg, CGRectMake(0, 0, lw, lh));

        // First render AppKit/NSThemeFrame views into NSGraphicsContext, then overlay CALayer tree
        // (SwiftUI / layer-backed views) when present.
        NSGraphicsContext *nsCtx = [NSGraphicsContext graphicsContextWithCGContext:cg flipped:NO];
        if (nsCtx) {
            [NSGraphicsContext saveGraphicsState];
            [NSGraphicsContext setCurrentContext:nsCtx];
            @try {
                [rootView displayRectIgnoringOpacity:rootView.bounds inContext:nsCtx];
            } @catch (NSException *ex) {
                (void)ex;
            }
            [NSGraphicsContext restoreGraphicsState];
        }
        if (rootView.layer) {
            @try {
                [rootView.layer renderInContext:cg];
                render_swiftui_overlay(rootView.layer, rootView.layer, cg, 1.0, 0,
                                       (float)bgR, (float)bgG, (float)bgB, NO, 0, 0, 0, 0);
                render_swiftui_overlay(rootView.layer, rootView.layer, cg, 1.0, 1,
                                       (float)bgR, (float)bgG, (float)bgB, NO, 0, 0, 0, 0);
            } @catch (NSException *ex) {
                (void)ex;
            }
        }
        // Composite the opaque window backdrop BEHIND all drawn content (DestinationOver) strictly
        // inside the rounded window contour, because NSThemeFrame -drawRect: clears the backing
        // store to alpha=0. Pixels outside clipPath remain 100% transparent (alpha=0).
        CGContextSaveGState(cg);
        CGContextSetBlendMode(cg, kCGBlendModeDestinationOver);
        CGContextSetRGBFillColor(cg, bgR, bgG, bgB, 1.0);
        CGContextFillRect(cg, CGRectMake(0, 0, lw, lh));
        CGContextRestoreGState(cg);

        if (clipPath) {
            CGContextAddPath(cg, clipPath);
            if (bgR < 0.5) {
                CGContextSetRGBStrokeColor(cg, 1.0, 1.0, 1.0, 0.18);
            } else {
                CGContextSetRGBStrokeColor(cg, 0.0, 0.0, 0.0, 0.14);
            }
            CGContextSetLineWidth(cg, 1.0);
            CGContextStrokePath(cg);
            CGPathRelease(clipPath);
        }
        CGContextRestoreGState(cg);
        CGContextFlush(cg);
        CGContextRelease(cg);
    }
    uint64_t h = hash_sample(base, (uint32_t)bpr, pw, ph);
    if (h != slot->last_hash || slot->rendered_frames < 2) {
        slot->last_hash = h;
        ++slot->rendered_frames;
        // Write-unlock presents the BGRA frame to VMIA's virtual WindowServer.
        IOSurfaceUnlock(slot->surface, 0, NULL);
    } else {
        // Unchanged frame: unlock read-only? Must match lock flags (0), so unlock anyway.
        IOSurfaceUnlock(slot->surface, 0, NULL);
    }
}

static void vmia_compositor_tick(void) {
    @autoreleasepool {
        static int tick_logs = 0;
        if (!NSApp || g_in_tick) return;
        g_in_tick = YES;
        @try {
        NSArray<NSWindow *> *wins = [NSApp windows];
        if (g_log && tick_logs < 6) {
            ++tick_logs;
            fprintf(stderr, "[VMIACompositor] tick=%d wins=%lu\n", tick_logs, (unsigned long)wins.count);
            for (NSWindow *w in wins) {
                fprintf(stderr, "  win=%p num=%ld vis=%d frame=%.0fx%.0f cv=%p title=%s\n",
                        (__bridge void *)w, (long)w.windowNumber, (int)w.isVisible,
                        w.frame.size.width, w.frame.size.height, (__bridge void *)w.contentView,
                        w.title ? w.title.UTF8String : "(nil)");
            }
        }
        NSWindow *mainNormal = nil;
        for (NSWindow *cand in wins) {
            if (cand && cand.contentView && cand.isVisible &&
                cand.level == NSNormalWindowLevel &&
                cand.frame.size.width >= 32.0 && cand.frame.size.height >= 32.0) {
                mainNormal = cand;
                break;
            }
        }
        NSInteger seen_wids[VMIA_COMP_MAX_WINDOWS];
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
            if (isNormal) {
                // Align normal guest NSWindow top-left with virtual screen (0, 0) so
                // SkyLight window-local pointer coordinates match NSEvent.locationInWindow,
                // [NSEvent mouseLocation], and SwiftUI/NSGestureRecognizer hit-testing natively.
                NSScreen *scr = win.screen ?: [NSScreen mainScreen];
                CGFloat screenH = (scr && scr.frame.size.height > 0.0) ? scr.frame.size.height : 900.0;
                NSPoint wantOrigin = NSMakePoint(0.0, screenH - frame.size.height);
                if (fabs(frame.origin.x - wantOrigin.x) > 0.5 || fabs(frame.origin.y - wantOrigin.y) > 0.5) {
                    [win setFrameOrigin:wantOrigin];
                    frame = win.frame;
                }
            }
            NSInteger popupParent = 0;
            int32_t popupX = 0, popupY = 0;
            if (isPopup && mainNormal && mainNormal != win) {
                NSRect mf = mainNormal.frame;
                popupParent = mainNormal.windowNumber;
                popupX = (int32_t)llround(frame.origin.x - mf.origin.x);
                popupY = (int32_t)llround((mf.origin.y + mf.size.height) - (frame.origin.y + frame.size.height));
            }
            NSView *rootView = win.contentView.superview ?: win.contentView;
            NSRect b = rootView.bounds;
            if (b.size.width < 32.0 || b.size.height < 32.0) {
                rootView = win.contentView;
                b = rootView.bounds;
            }
            if (b.size.width < 32.0 || b.size.height < 32.0) continue;
            if (n_seen < VMIA_COMP_MAX_WINDOWS) seen_wids[n_seen++] = win.windowNumber;
            CGFloat scale = win.backingScaleFactor;
            if (scale < 2.0 || scale > 3.0) scale = 2.0;
            uint32_t pw = (uint32_t)(b.size.width * scale + 0.5);
            uint32_t ph = (uint32_t)(b.size.height * scale + 0.5);
            if (pw > 3840) pw = 3840;
            if (ph > 2160) ph = 2160;
            VmiaCompWindow *slot = find_or_alloc_slot(win.windowNumber);
            if (!slot || !ensure_surface(slot, pw, ph, isPopup, popupParent, popupX, popupY)) continue;
            if (!render_window_gpu(rootView.layer, slot, b.size.width, b.size.height, pw, ph)) {
                render_window_cpu(win, rootView, slot, b.size.width, b.size.height, pw, ph);
            }
        }
        // Reap slots for closed/hidden windows (e.g. dismissed NSMenu/NSPopover) so
        // releasing their IOSurface immediately closes the corresponding host popup window.
        for (int i = 0; i < VMIA_COMP_MAX_WINDOWS; ++i) {
            if (!g_windows[i].surface) continue;
            NSInteger wid = g_windows[i].window_number;
            BOOL alive = NO;
            for (int j = 0; j < n_seen; ++j) {
                if (seen_wids[j] == wid) {
                    alive = YES;
                    break;
                }
            }
            if (!alive) {
                for (NSWindow *w in wins) {
                    if (w && w.windowNumber == wid && w.isMiniaturized) {
                        alive = YES;
                        break;
                    }
                }
            }
            if (!alive) release_slot(&g_windows[i]);
        }
        } @finally {
            g_force_redraw = NO;
            g_in_tick = NO;
        }
    }
}

static NSEvent *vmia_fix_event(NSApplication *app, NSEvent *event, BOOL *consumed) {
    if (consumed) *consumed = NO;
    if (!event) return nil;
    if (event.type == NSEventTypeApplicationDefined) {
        CGEventRef cgEv = event.CGEvent;
        CGPoint raw = cgEv ? CGEventGetLocation(cgEv) : CGPointZero;
        if (event.subtype == 0x5646 || raw.x == -1000.0 || event.locationInWindow.x == -1000.0) {
            BOOL focused = (event.subtype == 0x5646)
                               ? (event.data1 != 0)
                               : ((raw.x == -1000.0) ? (raw.y != 0.0) : (event.locationInWindow.y != 0.0));
            if (g_log) fprintf(stderr, "[VMIACompositor] focus event -> %d\n", (int)focused);
            if (g_app_focused != focused) {
                g_app_focused = focused;
                NSNotificationCenter *nc = [NSNotificationCenter defaultCenter];
                [nc postNotificationName:(focused ? NSApplicationDidBecomeActiveNotification
                                                  : NSApplicationDidResignActiveNotification)
                                  object:app];
                for (NSWindow *w in [app windows]) {
                    if (!w || !w.isVisible) continue;
                    [nc postNotificationName:(focused ? NSWindowDidBecomeKeyNotification
                                                      : NSWindowDidResignKeyNotification)
                                      object:w];
                    [nc postNotificationName:(focused ? NSWindowDidBecomeMainNotification
                                                      : NSWindowDidResignMainNotification)
                                      object:w];
                }
                vmia_schedule_tick(YES);
            }
            if (consumed) *consumed = YES;
            return nil;
        }
        if (raw.x == -2000.0) {
            NSPoint sz = event.locationInWindow;
            if (sz.x >= 64.0 && sz.y >= 64.0) {
                NSWindow *rw = [app windowWithWindowNumber:event.windowNumber];
                if (rw && rw.isVisible && rw.level == NSNormalWindowLevel) {
                    NSScreen *scr = rw.screen ?: [NSScreen mainScreen];
                    CGFloat screenH = (scr && scr.frame.size.height > 0.0) ? scr.frame.size.height : 900.0;
                    NSRect target = NSMakeRect(0.0, screenH - sz.y, sz.x, sz.y);
                    if (fabs(rw.frame.size.width - sz.x) > 1.0 || fabs(rw.frame.size.height - sz.y) > 1.0) {
                        [rw setFrame:target display:YES];
                        vmia_schedule_tick(YES);
                    }
                }
            }
            if (consumed) *consumed = YES;
            return nil;
        }
    }
    NSEventType et = event.type;
    if (et == NSEventTypeLeftMouseDown || et == NSEventTypeLeftMouseUp ||
        et == NSEventTypeLeftMouseDragged || et == NSEventTypeRightMouseDown ||
        et == NSEventTypeRightMouseUp || et == NSEventTypeRightMouseDragged ||
        et == NSEventTypeOtherMouseDown || et == NSEventTypeOtherMouseUp ||
        et == NSEventTypeOtherMouseDragged || et == NSEventTypeMouseMoved) {
        NSWindow *w = [app windowWithWindowNumber:event.windowNumber];
        if (!w) {
            for (NSWindow *cand in [app windows]) {
                if (cand && cand.isVisible && cand.frame.size.width >= 32.0) {
                    w = cand;
                    break;
                }
            }
        }
        if (et == NSEventTypeLeftMouseDown) g_pressed_mouse_buttons |= (1u << 0);
        else if (et == NSEventTypeLeftMouseUp) g_pressed_mouse_buttons &= ~(NSUInteger)(1u << 0);
        else if (et == NSEventTypeRightMouseDown) g_pressed_mouse_buttons |= (1u << 1);
        else if (et == NSEventTypeRightMouseUp) g_pressed_mouse_buttons &= ~(NSUInteger)(1u << 1);
        else if (et == NSEventTypeOtherMouseDown) g_pressed_mouse_buttons |= (1u << 2);
        else if (et == NSEventTypeOtherMouseUp) g_pressed_mouse_buttons &= ~(NSUInteger)(1u << 2);
        if (w) {
            NSRect f = w.frame;
            NSPoint loc = event.locationInWindow;
            CGEventRef cgEv = event.CGEvent;
            if (cgEv) {
                CGPoint raw = CGEventGetLocation(cgEv);
                // Recover exact window-local top-left coordinates by subtracting the exact
                // (popup_x, popup_y) origin that darwin_windowserver_encode_sls_event() added
                // (0, 0 for normal windows; slot->popup_x/y for popups, avoiding the 34px
                // menu-bar clamp discrepancy between screenH and mainNormal top).
                CGFloat winTopLeftX = 0.0;
                CGFloat winTopLeftY = 0.0;
                if (w.level != NSNormalWindowLevel) {
                    VmiaCompWindow *pslot = NULL;
                    for (int i = 0; i < VMIA_COMP_MAX_WINDOWS; ++i) {
                        if (g_windows[i].surface && g_windows[i].window_number == w.windowNumber) {
                            pslot = &g_windows[i];
                            break;
                        }
                    }
                    if (pslot && pslot->is_popup) {
                        winTopLeftX = (CGFloat)pslot->popup_x;
                        winTopLeftY = (CGFloat)pslot->popup_y;
                    } else {
                        NSScreen *scr = w.screen ?: [NSScreen mainScreen];
                        CGFloat screenH = (scr && scr.frame.size.height > 0.0) ? scr.frame.size.height : 900.0;
                        winTopLeftX = f.origin.x;
                        winTopLeftY = screenH - (f.origin.y + f.size.height);
                    }
                }
                CGFloat localX = raw.x - winTopLeftX;
                CGFloat localY = raw.y - winTopLeftY;
                if (localX >= -4.0 && localX <= f.size.width + 4.0 &&
                    localY >= -4.0 && localY <= f.size.height + 4.0) {
                    NSPoint fixedLoc = NSMakePoint(localX, f.size.height - localY);
                    g_mouse_screen_pt = NSMakePoint(f.origin.x + fixedLoc.x, f.origin.y + fixedLoc.y);
                    g_has_mouse_screen_pt = YES;
                    NSScreen *fscr = w.screen ?: [NSScreen mainScreen];
                    CGFloat fscreenH = (fscr && fscr.frame.size.height > 0.0) ? fscr.frame.size.height : 1080.0;
                    CGPoint fixedScreenTopLeft = CGPointMake(g_mouse_screen_pt.x, fscreenH - g_mouse_screen_pt.y);
                    // Build the corrected NSEvent from a mutated copy of the real CGEvent so BOTH
                    // CGEventGetLocation / kCGMouseEventWindowUnderMousePointer (used by NSMenu /
                    // NSMenuTrackingSession) AND NSEvent.locationInWindow are exact.
                    CGEventRef fixedCG = CGEventCreateCopy(cgEv);
                    if (fixedCG) {
                        CGEventSetLocation(fixedCG, fixedScreenTopLeft);
                        CGEventSetIntegerValueField(fixedCG, (CGEventField)51, w.windowNumber);
                        CGEventSetIntegerValueField(fixedCG, kCGMouseEventWindowUnderMousePointer, w.windowNumber);
                        CGEventSetIntegerValueField(
                            fixedCG, kCGMouseEventWindowUnderMousePointerThatCanHandleThisEvent, w.windowNumber);
                        NSEvent *cgFixed = [NSEvent eventWithCGEvent:fixedCG];
                        CFRelease(fixedCG);
                        if (cgFixed &&
                            fabs(cgFixed.locationInWindow.x - fixedLoc.x) <= 2.0 &&
                            fabs(cgFixed.locationInWindow.y - fixedLoc.y) <= 2.0) {
                            event = cgFixed;
                        } else if (fabs(loc.x - fixedLoc.x) > 0.5 || fabs(loc.y - fixedLoc.y) > 0.5) {
                            NSInteger clicks = (et == NSEventTypeMouseMoved) ? 0 : event.clickCount;
                            float press = (et == NSEventTypeMouseMoved) ? 0.0f : event.pressure;
                            NSEvent *fixed = [NSEvent mouseEventWithType:et
                                                                location:fixedLoc
                                                           modifierFlags:event.modifierFlags
                                                               timestamp:event.timestamp
                                                            windowNumber:w.windowNumber
                                                                 context:nil
                                                             eventNumber:event.eventNumber
                                                              clickCount:clicks
                                                                pressure:press];
                            if (fixed) event = fixed;
                        }
                    }
                }
            }
        }
    }
    return event;
}

static NSEvent *vmia_swizzled_nextEvent(NSApplication *self, SEL _cmd, NSEventMask mask,
                                        NSDate *expiration, NSRunLoopMode mode, BOOL deqFlag) {
    for (int guard = 0; guard < 16; ++guard) {
        NSEvent *ev = ((NSEvent *(*)(id, SEL, NSEventMask, NSDate *, NSRunLoopMode, BOOL))g_orig_nextEvent)(
            self, _cmd, mask, expiration, mode, deqFlag);
        if (!ev) return nil;
        BOOL consumed = NO;
        NSEvent *fixed = vmia_fix_event(self, ev, &consumed);
        if (consumed) {
            if (!deqFlag) {
                // Remove consumed synthetic focus event even when caller only peeked.
                (void)((NSEvent *(*)(id, SEL, NSEventMask, NSDate *, NSRunLoopMode, BOOL))g_orig_nextEvent)(
                    self, _cmd, mask, [NSDate distantPast], mode, YES);
            }
            continue;
        }
        if (fixed && (fixed.type == NSEventTypeLeftMouseUp || fixed.type == NSEventTypeLeftMouseDown ||
                      fixed.type == NSEventTypeKeyDown)) {
            vmia_schedule_tick(YES);
        }
        return fixed;
    }
    return nil;
}

static void vmia_swizzled_sendEvent(NSApplication *self, SEL _cmd, NSEvent *event) {
    if (event) {
        NSEventType et = event.type;
        if (g_log && (et == NSEventTypeLeftMouseDown || et == NSEventTypeLeftMouseUp ||
                      et == NSEventTypeKeyDown)) {
            NSPoint loc = event.locationInWindow;
            fprintf(stderr, "[VMIACompositor] sendEvent type=%ld winNum=%ld evNum=%ld loc=(%.1f,%.1f)\n",
                    (long)et, (long)event.windowNumber, (long)event.eventNumber, loc.x, loc.y);
        }
    }
    ((void (*)(id, SEL, NSEvent *))g_orig_sendEvent)(self, _cmd, event);
    if (event && (event.type == NSEventTypeLeftMouseDown || event.type == NSEventTypeLeftMouseUp ||
                  event.type == NSEventTypeKeyDown)) {
        vmia_schedule_tick(NO);
    }
}

static void vmia_compositor_start_timer(void) {
    if (g_started) return;
    g_started = YES;
    g_mtl_device = MTLCreateSystemDefaultDevice();
    if (g_mtl_device) {
        g_mtl_queue = [g_mtl_device newCommandQueue];
        g_use_gpu = (g_mtl_queue != nil);
    }
    Method m = class_getInstanceMethod([NSWindow class], @selector(orderWindow:relativeTo:));
    if (m) {
        g_orig_orderWindow = method_setImplementation(m, (IMP)vmia_swizzled_orderWindow);
    }
    Method mSend = class_getInstanceMethod([NSApplication class], @selector(sendEvent:));
    if (mSend) {
        g_orig_sendEvent = method_setImplementation(mSend, (IMP)vmia_swizzled_sendEvent);
    }
    Method mNext = class_getInstanceMethod([NSApplication class],
                                           @selector(nextEventMatchingMask:untilDate:inMode:dequeue:));
    if (mNext) {
        g_orig_nextEvent = method_setImplementation(mNext, (IMP)vmia_swizzled_nextEvent);
    }
    Method mAct = class_getInstanceMethod([NSApplication class], @selector(isActive));
    if (mAct) method_setImplementation(mAct, (IMP)vmia_isActive);
    Method mKey = class_getInstanceMethod([NSWindow class], @selector(isKeyWindow));
    if (mKey) method_setImplementation(mKey, (IMP)vmia_isKeyWindow);
    Method mMain = class_getInstanceMethod([NSWindow class], @selector(isMainWindow));
    if (mMain) method_setImplementation(mMain, (IMP)vmia_isMainWindow);
    Method mMouseLoc = class_getClassMethod([NSEvent class], @selector(mouseLocation));
    if (mMouseLoc) g_orig_mouseLocation = method_setImplementation(mMouseLoc, (IMP)vmia_mouseLocation);
    Method mPressed = class_getClassMethod([NSEvent class], @selector(pressedMouseButtons));
    if (mPressed) g_orig_pressedMouseButtons = method_setImplementation(mPressed, (IMP)vmia_pressedMouseButtons);
    Method mWinAtPt = class_getClassMethod([NSWindow class],
                                           @selector(windowNumberAtPoint:belowWindowWithWindowNumber:));
    if (mWinAtPt) method_setImplementation(mWinAtPt, (IMP)vmia_windowNumberAtPoint);
    [[NSNotificationCenter defaultCenter]
        addObserverForName:NSApplicationDidFinishLaunchingNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    vmia_compositor_tick();
                    if (!g_ns_timer) {
                        g_ns_timer = [NSTimer timerWithTimeInterval:0.033
                                                            repeats:YES
                                                              block:^(NSTimer *t) {
                                                                  (void)t;
                                                                  vmia_compositor_tick();
                                                              }];
                        [[NSRunLoop mainRunLoop] addTimer:g_ns_timer forMode:NSRunLoopCommonModes];
                    }
                }];
    [[NSNotificationCenter defaultCenter]
        addObserverForName:NSWindowDidUpdateNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    vmia_schedule_tick(NO);
                }];
}

__attribute__((constructor))
static void vmia_compositor_init(void) {
    Class appCls = NSClassFromString(@"NSApplication");
    if (!appCls) return;
    vmia_compositor_start_timer();
}
