#import <AppKit/AppKit.h>
#import <CoreGraphics/CoreGraphics.h>
#include <stdio.h>
#include <unistd.h>

@interface Fixture : NSObject <NSWindowDelegate>
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic, strong) NSButton *button;
@property(nonatomic) int result;
- (void)openWindow;
@end

@implementation Fixture
- (void)openWindow {
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 360, 144)
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    self.window.releasedWhenClosed = NO;
    self.window.delegate = self;
    self.window.title = @"VMIA Darwin ABI";
    NSButton *button = [NSButton buttonWithTitle:@"Write to parent" target:self action:@selector(send:)];
    button.frame = NSMakeRect(95, 51, 170, 36);
    self.button = button;
    [self.window.contentView addSubview:button];
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
    fprintf(stderr, "AppKit window number %ld, visible %d\n", (long)self.window.windowNumber, self.window.isVisible);
}

#if VMIA_APPKIT_SMOKE_EVENTS
- (void)performClickAndClose {
    [self.button performClick:nil];
    [self.window performClose:nil];
}
#endif

- (void)send:(NSButton *)sender {
    static const char message[] = "Darwin child wrote this\n";
    ssize_t written = write(9, message, sizeof(message) - 1);
    self.result = written == sizeof(message) - 1 ? 0 : 1;
    fprintf(stderr, "AppKit button wrote %zd bytes\n", written);
    sender.enabled = NO;
}

- (void)windowWillClose:(NSNotification *)notification {
    (void)notification;
    fputs("AppKit closed window\n", stderr);
    [NSApp stop:nil];
}
@end

int main(void) {
    @autoreleasepool {
        CGDirectDisplayID display = 0;
        uint32_t count = 0;
        if (CGGetActiveDisplayList(1, &display, &count) || !count || !display) return 2;
        NSApplication *app = NSApplication.sharedApplication;
        fputs("AppKit created NSApplication\n", stderr);
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        Fixture *fixture = [Fixture new];
        fixture.result = 1;
        [fixture openWindow];
        if (fixture.window.windowNumber <= 0 || !fixture.window.isVisible) return 3;
#if VMIA_APPKIT_SMOKE_EVENTS
        [fixture performClickAndClose];
        if (fixture.window.isVisible) return 4;
#else
        fputs("AppKit entering run loop\n", stderr);
        [app run];
#endif
        return fixture.result;
    }
}
