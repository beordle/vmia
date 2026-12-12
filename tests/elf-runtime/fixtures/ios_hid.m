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
static _Atomic unsigned gesture;
static unsigned samples;
enum { edgeGesture = 3 + 3 * 4, expectedGestures = edgeGesture + 1 };
static bool valid = true;

// Independent expected geometry in the 1280x720 viewer. The small framebuffer
// client and the default Settings screen have different pillarboxes.
#if VMIA_TEST_SETTINGS_VIEWPORT
enum { viewLeft = 474, viewWidth = 332 };
#else
enum { viewLeft = 460, viewWidth = 360 };
#endif

static double touch_x(int x) {
    return (double)(x - viewLeft) / viewWidth;
}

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
    if (!gesture) {
        if (fabs(x - touch_x(730)) > 0.001 || fabs(y - 0.25) > 0.001 || down != (samples == 0)) valid = false;
    } else if (gesture >= 3 && gesture < edgeGesture) {
        // Three bursts of two trips into General and back, crossing the ring boundary.
        bool back = gesture % 2 == 0;
        double targetX = touch_x(back ? 506 : 626);
        double targetY = (back ? 40 : 233) / 720.0;
        if (fabs(x - targetX) > 0.001 || fabs(y - targetY) > 0.001 ||
            down != (samples == 0)) valid = false;
    } else {
        // Check the two page swipes and the separate Settings edge gesture.
        bool left = gesture == 1, edge = gesture == edgeGesture;
        double start = touch_x(edge ? 477 : (left ? 745 : 537));
        double end = touch_x(edge ? 733 : (left ? 537 : 745));
        double expectedX = down ? start + (end - start) * samples / 16 : end;
        if (fabs(y - (edge ? 360 : 512) / 720.0) > 0.001 || fabs(x - expectedX) > 0.001 ||
            down != (samples < 17)) valid = false;
    }
    if (!valid)
        fprintf(stderr, "HID mismatch at gesture %u sample %u: x=%.5f y=%.5f down=%d\n",
                gesture, samples, x, y, down);
    if (down) {
        ++samples;
    } else {
        samples = 0;
        if (++gesture == expectedGestures) dispatch_semaphore_signal(released);
    }
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc != 3 || !dlopen(argv[1], RTLD_NOW)) return 1;
#if VMIA_TEST_SETTINGS_VIEWPORT
        setenv("SIMULATOR_MAINSCREEN_WIDTH", "1179", 1);
        setenv("SIMULATOR_MAINSCREEN_HEIGHT", "2556", 1);
#else
        setenv("SIMULATOR_MAINSCREEN_WIDTH", "320", 1);
        setenv("SIMULATOR_MAINSCREEN_HEIGHT", "640", 1);
#endif
        released = dispatch_semaphore_create(0);
        id<HIDManager> manager __attribute__((objc_precise_lifetime)) =
            [(id<HIDManager>)[NSClassFromString(@"VMIASimHIDManager") alloc] initUsingHIDService:kCFBooleanTrue error:NULL];
        if (!manager || !touchscreen) return 2;
        FILE *ready = fopen(argv[2], "w");
        if (!ready) return 3;
        fclose(ready);
        if (dispatch_semaphore_wait(released, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC))) {
            fprintf(stderr, "HID timed out after %u gestures\n", gesture);
            return 4;
        }
        return valid && gesture == expectedGestures ? 0 : 5;
    }
}
