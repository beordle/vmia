#pragma clang diagnostic push
#pragma clang diagnostic ignored "-Wnullability-completeness"
#include "../../runtime/display/display_cocoa.m"
#pragma clang diagnostic pop

#include <assert.h>

@interface MinimizeTestWindow : VmiaWindow
@property (nonatomic) unsigned minimizeRequests;
@end

@implementation MinimizeTestWindow
- (void)miniaturize:(id)sender {
    (void)sender;
    self.minimizeRequests++;
}
@end

static void expect_pixels(CocoaDisplay *display, const uint32_t *source, int alpha) {
    // Offset the source by one pixel and retain the padded source stride.
    hal_win_present_argb(display, 1, source + 1, 1, 2, 2 * sizeof(*source), 1, alpha);
    const VmiaFrameSlot *slot = &display->slots[0];
    IOSurfaceRef surface = slot->surfs[slot->front_idx];
    assert(surface && IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
    const uint8_t *row = IOSurfaceGetBaseAddress(surface);
    size_t stride = IOSurfaceGetBytesPerRow(surface);
    uint32_t mask = alpha ? 0 : 0xff000000u;
    assert(*(const uint32_t *)row == (source[1] | mask));
    assert(*(const uint32_t *)(row + stride) == (source[3] | mask));
    assert(IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL) == kIOReturnSuccess);
}

static void check_zoom_and_restore(void) {
    [NSApplication sharedApplication];
    VmiaWindowController *controller = [[VmiaWindowController alloc] init];
    MinimizeTestWindow *window = [[MinimizeTestWindow alloc] initWithContentRect:NSMakeRect(130, 130, 280, 180)
        styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskResizable | NSWindowStyleMaskMiniaturizable
        backing:NSBackingStoreBuffered defer:NO];
    controller->_window = window;
    controller->_view = [[VmiaSurfaceView alloc] initWithFrame:NSMakeRect(0, 0, 280, 180)];
    window.contentView = controller->_view;
    window.delegate = controller;
    window.releasedWhenClosed = NO;
    const NSRect normal = window.frame;

    [controller applyWindowPolicy:(HostWindowPolicy){.native_resize = 1}];
    [controller zoomWindow:nil];
    const NSRect zoomed = window.frame;
    assert(controller->_maximized && !NSEqualRects(normal, zoomed));
    [controller applyMaximized:YES];
    assert(NSEqualRects(window.frame, zoomed));
    [controller zoomWindow:nil];
    assert(!controller->_maximized && NSEqualRects(window.frame, normal));

    NSEvent *minimize = [NSEvent keyEventWithType:NSEventTypeKeyDown location:NSZeroPoint
        modifierFlags:NSEventModifierFlagCommand timestamp:0 windowNumber:window.windowNumber
        context:nil characters:@"m" charactersIgnoringModifiers:@"m" isARepeat:NO keyCode:46];
    assert([window performKeyEquivalent:minimize] && window.minimizeRequests == 1);

    [controller applyWindowPolicy:(HostWindowPolicy){0}];
    assert(![controller windowShouldZoom:window toFrame:zoomed]);
    assert(!controller->_maximized && NSEqualRects(window.frame, normal));
    [window close];
}

int main(void) {
    check_zoom_and_restore();
    VmiaWindowController *controller = [[VmiaWindowController alloc] init];
    controller->_sizeLimits = (HostWindowSizeLimits){160, 233, 400, 0};
    assert(NSEqualSizes([controller constrainedContentSize:NSMakeSize(80, 140)], NSMakeSize(160, 233)));
    assert(NSEqualSizes([controller constrainedContentSize:NSMakeSize(500, 600)], NSMakeSize(400, 600)));

    CocoaDisplay *display = calloc(1, sizeof(*display));
    assert(display && pthread_mutex_init(&display->frame_lock, NULL) == 0);
    // Exercise synchronous frame copies without scheduling Cocoa presentation.
    display->slots[0].win_id = 1;
    display->slots[0].present_queued = 1;
    const uint32_t source[] = {0, 0x00000506u, 0, 0x80090403u};
    expect_pixels(display, source, 0);
    expect_pixels(display, source, 1);
    release_frame_slot_locked(&display->slots[0]);
    pthread_mutex_destroy(&display->frame_lock);
    free(display);
    puts("Cocoa pixels, size limits, minimize shortcut, maximize and restore verified");
    return 0;
}
