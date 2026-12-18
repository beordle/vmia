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
#import <objc/runtime.h>

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { VMIA_COMP_MAX_WINDOWS = 16 };

typedef struct {
    NSInteger window_number;
    IOSurfaceRef surface;
    uint32_t width;
    uint32_t height;
    uint32_t bpr;
    uint64_t last_hash;
    int rendered_frames;
} VmiaCompWindow;

static VmiaCompWindow g_windows[VMIA_COMP_MAX_WINDOWS];
static BOOL g_started = NO;
static BOOL g_use_gpu = NO;
static id<MTLDevice> g_mtl_device = nil;
static NSTimer *g_ns_timer = nil;
static IMP g_orig_orderWindow = NULL;

static void vmia_compositor_tick(void);

static void vmia_swizzled_orderWindow(NSWindow *self, SEL _cmd, NSWindowOrderingMode place, NSInteger otherWin) {
    ((void (*)(id, SEL, NSWindowOrderingMode, NSInteger))g_orig_orderWindow)(self, _cmd, place, otherWin);
    if (place != NSWindowOut) {
        vmia_compositor_tick();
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

static VmiaCompWindow *find_or_alloc_slot(NSInteger win_num) {
    for (int i = 0; i < VMIA_COMP_MAX_WINDOWS; ++i) {
        if (g_windows[i].surface && g_windows[i].window_number == win_num) return &g_windows[i];
    }
    for (int i = 0; i < VMIA_COMP_MAX_WINDOWS; ++i) {
        if (!g_windows[i].surface) {
            memset(&g_windows[i], 0, sizeof(g_windows[i]));
            g_windows[i].window_number = win_num;
            return &g_windows[i];
        }
    }
    return &g_windows[0];
}

static BOOL ensure_surface(VmiaCompWindow *slot, uint32_t w, uint32_t h) {
    if (slot->surface && slot->width == w && slot->height == h) return YES;
    if (slot->surface) {
        CFRelease(slot->surface);
        slot->surface = NULL;
    }
    uint32_t bpr = (w * 4u + 63u) & ~63u;
    NSDictionary *props = @{
        (id)kIOSurfaceWidth: @(w),
        (id)kIOSurfaceHeight: @(h),
        (id)kIOSurfaceBytesPerElement: @(4),
        (id)kIOSurfaceBytesPerRow: @(bpr),
        (id)kIOSurfaceAllocSize: @((uint64_t)bpr * (uint64_t)h),
        (id)kIOSurfacePixelFormat: @(0x42475241u), // 'BGRA'
    };
    slot->surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
    if (!slot->surface) {
        if (g_log) fprintf(stderr, "[VMIACompositor] IOSurfaceCreate FAILED %ux%u bpr=%u\n", w, h, bpr);
        return NO;
    }
    if (g_log) {
        fprintf(stderr, "[VMIACompositor] IOSurfaceCreate OK %ux%u bpr=%u id=%u\n",
                w, h, (uint32_t)IOSurfaceGetBytesPerRow(slot->surface), (unsigned)IOSurfaceGetID(slot->surface));
    }
    slot->width = w;
    slot->height = h;
    slot->bpr = (uint32_t)IOSurfaceGetBytesPerRow(slot->surface);
    slot->last_hash = 0;
    slot->rendered_frames = 0;
    return YES;
}

static BOOL render_window_gpu(CALayer *rootLayer, VmiaCompWindow *slot, uint32_t pw, uint32_t ph) {
    if (!g_use_gpu || !g_mtl_device || !rootLayer) return NO;
    Class caRendererCls = NSClassFromString(@"CARenderer");
    if (!caRendererCls || ![caRendererCls respondsToSelector:@selector(rendererWithMTLTexture:options:)])
        return NO;
    MTLTextureDescriptor *td = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                  width:pw
                                                                                 height:ph
                                                                              mipmapped:NO];
    td.usage = MTLTextureUsageRenderTarget | MTLTextureUsageShaderRead;
    id<MTLTexture> tex = [g_mtl_device newTextureWithDescriptor:td iosurface:slot->surface plane:0];
    if (!tex) return NO;
    CARenderer *renderer = [caRendererCls rendererWithMTLTexture:tex options:nil];
    if (!renderer) return NO;
    renderer.bounds = CGRectMake(0, 0, pw, ph);
    renderer.layer = rootLayer;
    CFTimeInterval now = CACurrentMediaTime();
    [renderer beginFrameAtTime:now timeStamp:NULL];
    [renderer addUpdateRect:renderer.bounds];
    [renderer render];
    [renderer endFrame];
    // Bump IOSurface seed so VMIA's virtual WindowServer presents the GPU-composited frame.
    if (IOSurfaceLock(slot->surface, 0, NULL) == kIOReturnSuccess) {
        IOSurfaceUnlock(slot->surface, 0, NULL);
    }
    return YES;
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
        // Fill window background (opaque light/dark macOS window backdrop).
        CGFloat bgR = 0.94, bgG = 0.94, bgB = 0.94, bgA = 1.0;
        NSColor *bg = [win.backgroundColor colorUsingColorSpace:[NSColorSpace sRGBColorSpace]];
        if (bg) [bg getRed:&bgR green:&bgG blue:&bgB alpha:&bgA];
        if (bgA < 0.05) { bgR = 0.94; bgG = 0.94; bgB = 0.94; bgA = 1.0; }
        CGContextSetRGBFillColor(cg, bgR, bgG, bgB, bgA);
        CGContextFillRect(cg, CGRectMake(0, 0, pw, ph));

        CGFloat sx = lw > 0 ? (CGFloat)pw / lw : 1.0;
        CGFloat sy = lh > 0 ? (CGFloat)ph / lh : 1.0;
        CGContextSaveGState(cg);
        CGContextScaleCTM(cg, sx, sy);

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
            } @catch (NSException *ex) {
                (void)ex;
            }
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
        if (!NSApp) return;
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
        for (NSWindow *win in wins) {
            if (!win || !win.contentView) continue;
            NSRect frame = win.frame;
            if (frame.size.width < 32.0 || frame.size.height < 32.0) continue;
            // Skip hidden/offscreen helper windows; render only visible windows.
            if (!win.isVisible) continue;
            NSView *rootView = win.contentView.superview ?: win.contentView;
            NSRect b = rootView.bounds;
            if (b.size.width < 32.0 || b.size.height < 32.0) {
                rootView = win.contentView;
                b = rootView.bounds;
            }
            if (b.size.width < 32.0 || b.size.height < 32.0) continue;
            CGFloat scale = win.backingScaleFactor;
            if (scale < 1.0 || scale > 3.0) scale = 1.0;
            uint32_t pw = (uint32_t)(b.size.width * scale + 0.5);
            uint32_t ph = (uint32_t)(b.size.height * scale + 0.5);
            if (pw > 3840) pw = 3840;
            if (ph > 2160) ph = 2160;
            VmiaCompWindow *slot = find_or_alloc_slot(win.windowNumber);
            if (!ensure_surface(slot, pw, ph)) continue;
            if (!render_window_gpu(rootView.layer, slot, pw, ph)) {
                render_window_cpu(win, rootView, slot, b.size.width, b.size.height, pw, ph);
            }
        }
    }
}

static void vmia_compositor_start_timer(void) {
    if (g_started) return;
    g_started = YES;
    Method m = class_getInstanceMethod([NSWindow class], @selector(orderWindow:relativeTo:));
    if (m) {
        g_orig_orderWindow = method_setImplementation(m, (IMP)vmia_swizzled_orderWindow);
    }
    [[NSNotificationCenter defaultCenter]
        addObserverForName:NSApplicationDidFinishLaunchingNotification
                    object:nil
                     queue:[NSOperationQueue mainQueue]
                usingBlock:^(NSNotification *note) {
                    (void)note;
                    vmia_compositor_tick();
                    if (!g_ns_timer) {
                        g_ns_timer = [NSTimer timerWithTimeInterval:0.25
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
                    static CFAbsoluteTime last_t = 0;
                    CFAbsoluteTime now = CFAbsoluteTimeGetCurrent();
                    if (now - last_t >= 0.1) {
                        last_t = now;
                        vmia_compositor_tick();
                    }
                }];
}

__attribute__((constructor))
static void vmia_compositor_init(void) {
    Class appCls = NSClassFromString(@"NSApplication");
    if (!appCls) return;
    vmia_compositor_start_timer();
}
