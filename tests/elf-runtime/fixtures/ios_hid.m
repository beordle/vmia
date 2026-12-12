// Receive events in place of the window server. IOKit creates the actual service and events.
#import <Foundation/Foundation.h>
#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>

@protocol HIDManager
- (instancetype)initUsingHIDService:(CFTypeRef)system error:(NSError **)error;
@end

static CFTypeRef touchscreen;
static dispatch_semaphore_t released;
static unsigned gesture, samples;
static double previousX;
static bool valid = true;

void _IOHIDEventSystemAddService(CFTypeRef system, CFTypeRef service) {
    Boolean (*conforms)(CFTypeRef, uint32_t, uint32_t) = dlsym(RTLD_DEFAULT, "IOHIDServiceConformsTo");
    if (system == kCFBooleanTrue && conforms && conforms(service, 13, 4)) touchscreen = service;
}

void _IOHIDEventSystemRemoveService(CFTypeRef system, CFTypeRef service) {
    if (system == kCFBooleanTrue && service == touchscreen) touchscreen = NULL;
}

void _IOHIDServiceDispatchEvent(CFTypeRef service, CFTypeRef event) {
    CFIndex (*field)(CFTypeRef, uint32_t) = dlsym(RTLD_DEFAULT, "IOHIDEventGetIntegerValue");
    double (*axis)(CFTypeRef, uint32_t) = dlsym(RTLD_DEFAULT, "IOHIDEventGetFloatValue");
    CFArrayRef (*children)(CFTypeRef) = dlsym(RTLD_DEFAULT, "IOHIDEventGetChildren");
    CFArrayRef list = children ? children(event) : NULL;
    if (!field || !axis || service != touchscreen || !list || CFArrayGetCount(list) != 1 ||
        field(event, 0xb0004) != 3 || !field(event, 0xb0016) || !field(event, 0xb0019)) {
        valid = false;
        dispatch_semaphore_signal(released);
        return;
    }
    CFTypeRef finger = CFArrayGetValueAtIndex(list, 0);
    double x = axis(finger, 0xb0000), y = axis(finger, 0xb0001);
    bool down = field(finger, 0xb0009) != 0;
    // The 320x640 screen occupies x=[460,820) of the 1280x720 scanout.
    if (!gesture) {
        if (fabs(x - 0.75) > 0.001 || fabs(y - 0.25) > 0.001 || down != (samples == 0)) valid = false;
    } else {
        // Polling may coalesce intermediate moves, but both endpoints,
        // at least one intermediate position and the direction must survive.
        bool left = gesture == 1;
        double start = ((left ? 745 : 537) - 460) / 360.0;
        double end = ((left ? 537 : 745) - 460) / 360.0;
        if (fabs(y - 512 / 720.0) > 0.001 || (!samples && fabs(x - start) > 0.001) ||
            (samples && (left ? x > previousX : x < previousX)) ||
            (!down && (samples < 3 || fabs(x - end) > 0.001))) valid = false;
        previousX = x;
    }
    if (down) {
        ++samples;
    } else {
        samples = 0;
        if (++gesture == 3) dispatch_semaphore_signal(released);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3 || !dlopen(argv[1], RTLD_NOW)) return 1;
        setenv("SIMULATOR_MAINSCREEN_WIDTH", "320", 1);
        setenv("SIMULATOR_MAINSCREEN_HEIGHT", "640", 1);
        released = dispatch_semaphore_create(0);
        id<HIDManager> manager __attribute__((objc_precise_lifetime)) =
            [(id<HIDManager>)[NSClassFromString(@"VMIASimHIDManager") alloc] initUsingHIDService:kCFBooleanTrue error:NULL];
        if (!manager || !touchscreen) return 2;
        FILE *ready = fopen(argv[2], "w");
        if (!ready) return 3;
        fclose(ready);
        if (dispatch_semaphore_wait(released, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) return 4;
        return valid && gesture == 3 ? 0 : 5;
    }
}
