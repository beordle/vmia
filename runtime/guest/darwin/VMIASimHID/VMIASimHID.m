// VMIASimHID.m — Virtual SimulatorClientHIDSystemManager bundle for iOS Simulator guests on VMIA.
//
// Loaded dynamically by iOS's SimulatorClient.framework via SIMULATOR_HID_SYSTEM_MANAGER.
// Conforms to SimulatorClientHIDSystemManager so backboardd initializes its HID event system
// cleanly without Xcode's IndigoLegacyHIDServices host daemon.

#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <stdio.h>
#import <stdlib.h>

typedef struct __IOHIDEventSystem *IOHIDEventSystemRef;

@protocol SimulatorClientHIDSystemManager <NSObject>
- (instancetype)initUsingHIDService:(IOHIDEventSystemRef)hidService error:(NSError **)error;
@end

@interface VMIASimHIDManager : NSObject <SimulatorClientHIDSystemManager>
@property (nonatomic, assign) IOHIDEventSystemRef hidService;
@end

@implementation VMIASimHIDManager

- (instancetype)initUsingHIDService:(IOHIDEventSystemRef)hidService error:(NSError **)error {
    self = [super init];
    if (!self) return nil;
    if (error) *error = nil;
    if (hidService) {
        _hidService = (IOHIDEventSystemRef)CFRetain((CFTypeRef)hidService);
    }
    const char *log_root = getenv("SIMULATOR_LOG_ROOT");
    char path[512];
    if (log_root && *log_root)
        snprintf(path, sizeof(path), "%s/hid.log", log_root);
    else
        snprintf(path, sizeof(path), "/tmp/vmia-ios-hid.log");
    FILE *f = fopen(path, "a");
    if (f) {
        fprintf(f, "VMIASimHID: initialized with IOHIDEventSystemRef=%p in pid=%d\n",
                (void *)hidService, (int)getpid());
        fclose(f);
    }
    return self;
}

- (void)dealloc {
    if (_hidService) {
        CFRelease((CFTypeRef)_hidService);
        _hidService = NULL;
    }
}

@end
