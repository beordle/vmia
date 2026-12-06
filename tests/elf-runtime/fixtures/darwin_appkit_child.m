#import <AppKit/AppKit.h>
#include <unistd.h>

@interface Fixture : NSObject <NSApplicationDelegate>
@property(nonatomic, strong) NSWindow *window;
@property(nonatomic) int result;
@end

@implementation Fixture
- (void)applicationDidFinishLaunching:(NSNotification *)notification {
    (void)notification;
    self.window = [[NSWindow alloc] initWithContentRect:NSMakeRect(0, 0, 360, 144)
                                             styleMask:NSWindowStyleMaskTitled | NSWindowStyleMaskClosable
                                               backing:NSBackingStoreBuffered
                                                 defer:NO];
    self.window.title = @"VMIA Darwin ABI";
    NSButton *button = [NSButton buttonWithTitle:@"Write to parent" target:self action:@selector(send:)];
    button.frame = NSMakeRect(95, 51, 170, 36);
    [self.window.contentView addSubview:button];
    [self.window center];
    [self.window makeKeyAndOrderFront:nil];
    [NSApp activateIgnoringOtherApps:YES];
}

- (void)send:(NSButton *)sender {
    static const char message[] = "Darwin child wrote this\n";
    self.result = write(9, message, sizeof(message) - 1) == sizeof(message) - 1 ? 0 : 1;
    sender.enabled = NO;
}

- (BOOL)applicationShouldTerminateAfterLastWindowClosed:(NSApplication *)sender {
    (void)sender;
    [NSApp stop:nil];
    return NO;
}
@end

int main(void) {
    @autoreleasepool {
        NSApplication *app = NSApplication.sharedApplication;
        app.activationPolicy = NSApplicationActivationPolicyRegular;
        Fixture *fixture = [Fixture new];
        fixture.result = 1;
        app.delegate = fixture;
        [app run];
        return fixture.result;
    }
}
