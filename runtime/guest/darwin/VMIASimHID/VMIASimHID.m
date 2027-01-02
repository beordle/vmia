// VMIASimHID.m — Virtual SimulatorClientHIDSystemManager bundle for iOS Simulator guests on VMIA.
//
// Loaded dynamically by iOS's SimulatorClient.framework via SIMULATOR_HID_SYSTEM_MANAGER.
// Conforms to SimulatorClientHIDSystemManager so backboardd initializes its HID event system
// cleanly, and bridges VMIA's virtual IOKit VMIAPointer + VMIAKeyboard HID reports into native
// iOS IOHIDEvent digitizer (touch) and keyboard events dispatched to IOHIDEventSystemRef.

#include "../sim_screen.h"
#import <CoreFoundation/CoreFoundation.h>
#import <Foundation/Foundation.h>
#import <dispatch/dispatch.h>
#import <dlfcn.h>
#import <mach/mach.h>
#import <mach/mach_time.h>
#import <stdint.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>

typedef struct __IOHIDEventSystem *IOHIDEventSystemRef;
typedef struct __IOHIDEvent *IOHIDEventRef;
extern kern_return_t IORegistryEntryGetRegistryEntryID(io_object_t entry, uint64_t *entryID);

// Private IOKit HID event constructors resolved dynamically from loaded IOKit.framework.
typedef IOHIDEventRef (*fn_CreateDigitizerFingerEvent)(
    CFAllocatorRef allocator, uint64_t timestamp,
    uint32_t index, uint32_t identity, uint32_t eventMask,
    double x, double y, double z, double tipPressure, double twist,
    Boolean range, Boolean touch, uint32_t options);
typedef IOHIDEventRef (*fn_CreateKeyboardEvent)(
    CFAllocatorRef allocator, uint64_t timestamp,
    uint32_t usagePage, uint32_t usage, Boolean down, uint32_t options);
typedef void (*fn_DispatchEvent)(IOHIDEventSystemRef system, IOHIDEventRef event);

enum {
    kVMIADigitizerEventRange    = (1u << 0),
    kVMIADigitizerEventTouch    = (1u << 1),
    kVMIADigitizerEventPosition = (1u << 2),
    kVMIADigitizerType          = 0xb0004,
    kVMIADigitizerCollection    = 0xb0016,
    kVMIADigitizerIntegrated    = 0xb0019,
    kVMIADigitizerHand          = 3,
};

// Simulator IOKit virtual service ABI, legacy nine-slot callback table.
typedef struct {
    void (*open)(void);
    void (*close)(void);
    CFTypeRef (*copyProperty)(void *, void *, CFStringRef);
    void (*unused[6])(void);
} VMIAVirtualCallbacks;
typedef CFTypeRef (*fn_CreateVirtual)(CFAllocatorRef, uint64_t, const VMIAVirtualCallbacks *, void *, void *);
typedef void (*fn_ChangeService)(IOHIDEventSystemRef, CFTypeRef);
typedef void (*fn_ServiceDispatch)(CFTypeRef, IOHIDEventRef);
typedef void (*fn_SetInteger)(IOHIDEventRef, uint32_t, CFIndex);
typedef void (*fn_AppendEvent)(IOHIDEventRef, IOHIDEventRef, uint32_t);

static CFTypeRef vmia_touch_property(void *target, void *context, CFStringRef key) {
    (void)target;
    (void)context;
    NSDictionary *properties = @{
        @"PrimaryUsagePage": @13, @"PrimaryUsage": @4,
        @"DeviceUsagePairs": @[@{@"DeviceUsagePage": @13, @"DeviceUsage": @4}],
        @"Built-In": @YES, @"DisplayIntegrated": @YES, @"Product": @"VMIA Touchscreen",
    };
    return CFBridgingRetain(properties[(__bridge NSString *)key]);
}

@protocol SimulatorClientHIDSystemManager <NSObject>
- (instancetype)initUsingHIDService:(IOHIDEventSystemRef)hidService error:(NSError **)error;
@end

static void vmia_hid_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vmia_hid_log(const char *fmt, ...) {
    const char *log_root = getenv("SIMULATOR_LOG_ROOT");
    char path[512];
    if (log_root && *log_root)
        snprintf(path, sizeof(path), "%s/hid.log", log_root);
    else
        snprintf(path, sizeof(path), "/tmp/vmia-ios-hid.log");
    FILE *f = fopen(path, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

static io_connect_t vmia_open_hid_client(const char *service_name, uint64_t *entryID) {
    CFMutableDictionaryRef match = IOServiceMatching(service_name);
    if (!match) return MACH_PORT_NULL;
    io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, match);
    if (!svc) return MACH_PORT_NULL;
    io_connect_t conn = MACH_PORT_NULL;
    if (entryID) IORegistryEntryGetRegistryEntryID(svc, entryID);
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), DARWIN_HID_CONNECT_MANAGER, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == MACH_PORT_NULL) return MACH_PORT_NULL;
    uint64_t zero = 0;
    if (IOConnectCallMethod(conn, DARWIN_HID_OPEN, &zero, 1, NULL, 0, NULL, NULL, NULL, NULL) != KERN_SUCCESS) {
        IOServiceClose(conn);
        return MACH_PORT_NULL;
    }
    return conn;
}

@interface VMIASimHIDManager : NSObject <SimulatorClientHIDSystemManager> {
    IOHIDEventSystemRef _hidService;
    CFTypeRef _touchService;
    fn_ChangeService _removeService;
    fn_ServiceDispatch _serviceDispatch;
    fn_SetInteger _setInteger;
    fn_AppendEvent _appendEvent;
    VMIASimViewport _view;
    uint32_t _scanoutWidth, _scanoutHeight;
    BOOL _tracking;
    io_connect_t _ptrConn;
    io_connect_t _kbdConn;
    dispatch_queue_t _pollQueue;
    dispatch_source_t _pollTimer;
    fn_CreateDigitizerFingerEvent _createTouch;
    fn_CreateKeyboardEvent _createKey;
    fn_DispatchEvent _dispatchEvent;
    uint64_t _pointerSequence;
    uint8_t _prevButtons;
    uint16_t _prevX;
    uint16_t _prevY;
    uint16_t _prevKeys[6];
}
@end

@implementation VMIASimHIDManager

- (instancetype)initUsingHIDService:(IOHIDEventSystemRef)hidService error:(NSError **)error {
    self = [super init];
    if (!self) return nil;
    if (error) *error = nil;
    if (hidService) {
        _hidService = (IOHIDEventSystemRef)CFRetain((CFTypeRef)hidService);
    }
    _createTouch = (fn_CreateDigitizerFingerEvent)dlsym(RTLD_DEFAULT, "IOHIDEventCreateDigitizerFingerEvent");
    _createKey = (fn_CreateKeyboardEvent)dlsym(RTLD_DEFAULT, "IOHIDEventCreateKeyboardEvent");
    _dispatchEvent = (fn_DispatchEvent)dlsym(RTLD_DEFAULT, "_IOHIDEventSystemDispatchEvent");
    if (!_dispatchEvent) _dispatchEvent = (fn_DispatchEvent)dlsym(RTLD_DEFAULT, "IOHIDEventSystemDispatchEvent");
    uint64_t entryID = 0;
    _ptrConn = vmia_open_hid_client("VMIAAbsolutePointer", &entryID);
    _kbdConn = vmia_open_hid_client("VMIAKeyboard", NULL);

    // A digitizer must be registered before its events can be routed to the builtin display.
    fn_CreateVirtual create = dlsym(RTLD_DEFAULT, "_IOHIDServiceCreateVirtual");
    fn_ChangeService add = dlsym(RTLD_DEFAULT, "_IOHIDEventSystemAddService");
    _removeService = dlsym(RTLD_DEFAULT, "_IOHIDEventSystemRemoveService");
    _serviceDispatch = dlsym(RTLD_DEFAULT, "_IOHIDServiceDispatchEvent");
    _setInteger = dlsym(RTLD_DEFAULT, "IOHIDEventSetIntegerValue");
    _appendEvent = dlsym(RTLD_DEFAULT, "IOHIDEventAppendEvent");
    if (_hidService && _ptrConn && entryID && create && add && _removeService &&
        _serviceDispatch && _setInteger && _appendEvent && _createTouch) {
        const VMIAVirtualCallbacks callbacks = {.copyProperty = vmia_touch_property};
        _touchService = create(kCFAllocatorDefault, entryID, &callbacks, NULL, NULL);
        if (_touchService) add(_hidService, _touchService);
    }
    uint32_t width, height;
    vmia_screen_dims(&width, &height, NULL);
    io_connect_t display = vmia_sim_open_display(&_scanoutWidth, &_scanoutHeight);
    if (display) IOServiceClose(display);
    _view = vmia_sim_viewport(width, height, _scanoutWidth, _scanoutHeight);

    vmia_hid_log("VMIASimHID: initialized IOHIDEventSystemRef=%p pid=%d ptr=%u kbd=%u touch_fn=%p key_fn=%p dispatch_fn=%p\n",
                 (void *)hidService, (int)getpid(), _ptrConn, _kbdConn,
                 (void *)_createTouch, (void *)_createKey, (void *)_dispatchEvent);

    if (_touchService) {
        _pointerSequence = UINT64_MAX;
        [self pollPointer];
    }
    if (_touchService || (_hidService && _dispatchEvent && _kbdConn && _createKey)) {
        _pollQueue = dispatch_queue_create("com.vmia.VMIASimHID.poll", DISPATCH_QUEUE_SERIAL);
        _pollTimer = dispatch_source_create(DISPATCH_SOURCE_TYPE_TIMER, 0, 0, _pollQueue);
        dispatch_source_set_timer(_pollTimer, DISPATCH_TIME_NOW, 16 * NSEC_PER_MSEC, 4 * NSEC_PER_MSEC);
        __weak VMIASimHIDManager *weakSelf = self;
        dispatch_source_set_event_handler(_pollTimer, ^{
            [weakSelf pollHostHID];
        });
        dispatch_resume(_pollTimer);
    }
    return self;
}

- (void)dispatchTouch:(Boolean)down mask:(uint32_t)mask x:(double)x y:(double)y {
    uint64_t ts = mach_absolute_time();
    IOHIDEventRef hand = _createTouch(kCFAllocatorDefault, ts, 0, 0, mask, x, y, 0, 0, 0, down, down, 0);
    if (!hand) return;
    IOHIDEventRef finger = _createTouch(kCFAllocatorDefault, ts, 1, 1, mask, x, y, 0, down, 0, down, down, 0);
    if (finger) {
        _setInteger(hand, kVMIADigitizerType, kVMIADigitizerHand);
        _setInteger(hand, kVMIADigitizerCollection, 1);
        _setInteger(hand, kVMIADigitizerIntegrated, 1);
        _setInteger(finger, kVMIADigitizerIntegrated, 1);
        _appendEvent(hand, finger, 0);
        _serviceDispatch(_touchService, hand);
        CFRelease(finger);
    }
    CFRelease(hand);
}

- (void)pollPointer {
    DarwinHIDPointerBatch batch;
    size_t size = sizeof(batch);
    if (IOConnectCallMethod(_ptrConn, DARWIN_HID_COPY_POINTER_REPORTS, &_pointerSequence, 1,
                            NULL, 0, NULL, NULL, &batch, &size) != KERN_SUCCESS ||
        size != sizeof(batch) || batch.count > sizeof(batch.reports) / sizeof(batch.reports[0])) return;
    _pointerSequence = batch.sequence;
    for (size_t i = 0; i < batch.count; ++i) {
        uint64_t report = batch.reports[i];
        uint8_t buttons = (report >> 32) & 1u;
        uint16_t rx = (uint16_t)report;
        uint16_t ry = (uint16_t)(report >> 16);
        if (buttons != _prevButtons || (buttons && (rx != _prevX || ry != _prevY))) {
            uint32_t mask = 0;
            if (buttons != _prevButtons) mask |= kVMIADigitizerEventRange | kVMIADigitizerEventTouch;
            if (rx != _prevX || ry != _prevY || buttons) mask |= kVMIADigitizerEventPosition;
            double nx, ny;
            int insideX = vmia_sim_axis(rx, _scanoutWidth, _view.x, _view.width, &nx);
            int insideY = vmia_sim_axis(ry, _scanoutHeight, _view.y, _view.height, &ny);
            if (buttons && !_prevButtons) _tracking = insideX && insideY;
            if (_tracking) [self dispatchTouch:buttons mask:mask x:nx y:ny];
            if (!buttons) _tracking = NO;
            _prevButtons = buttons;
            _prevX = rx;
            _prevY = ry;
        }
    }
}

- (void)pollHostHID {
    if (!_hidService) return;
    uint64_t get_args[3] = {0, 0, 0};
    if (_touchService) [self pollPointer];

    if (_kbdConn != MACH_PORT_NULL && _createKey && _dispatchEvent) {
        uint8_t report[8] = {0};
        size_t out_sz = sizeof(report);
        if (IOConnectCallMethod(_kbdConn, DARWIN_HID_GET_REPORT, get_args, 3,
                                NULL, 0, NULL, NULL, report, &out_sz) == KERN_SUCCESS && out_sz >= 8) {
            // Byte 1 (USB HID reserved) carries an optional explicit HID usage page
            // (e.g. 0x0C = Consumer Page for hardware Home/Menu usage 0x40); 0 defaults to 0x07 (Keyboard).
            uint16_t page = report[1] ? (uint16_t)report[1] : 0x07u;
            uint16_t curKeys[6] = {0};
            for (int i = 0; i < 6; ++i) {
                if (report[2 + i]) curKeys[i] = (uint16_t)((page << 8) | report[2 + i]);
            }
            uint64_t ts = mach_absolute_time();
            // Key releases (present in _prevKeys, absent in curKeys)
            for (int i = 0; i < 6; ++i) {
                uint16_t k = _prevKeys[i];
                if (!k) continue;
                int still = 0;
                for (int j = 0; j < 6; ++j) if (curKeys[j] == k) { still = 1; break; }
                if (!still) {
                    IOHIDEventRef ev = _createKey(kCFAllocatorDefault, ts, (uint32_t)(k >> 8), (uint32_t)(k & 0xFFu), false, 0);
                    if (ev) { _dispatchEvent(_hidService, ev); CFRelease(ev); }
                }
            }
            // Key presses (present in curKeys, absent in _prevKeys)
            for (int i = 0; i < 6; ++i) {
                uint16_t k = curKeys[i];
                if (!k) continue;
                int had = 0;
                for (int j = 0; j < 6; ++j) if (_prevKeys[j] == k) { had = 1; break; }
                if (!had) {
                    IOHIDEventRef ev = _createKey(kCFAllocatorDefault, ts, (uint32_t)(k >> 8), (uint32_t)(k & 0xFFu), true, 0);
                    if (ev) { _dispatchEvent(_hidService, ev); CFRelease(ev); }
                }
            }
            memcpy(_prevKeys, curKeys, sizeof(_prevKeys));
        }
    }
}

- (void)dealloc {
    if (_pollTimer) {
        dispatch_source_cancel(_pollTimer);
        _pollTimer = nil;
    }
    if (_touchService) {
        _removeService(_hidService, _touchService);
        CFRelease(_touchService);
    }
    if (_ptrConn != MACH_PORT_NULL) { IOServiceClose(_ptrConn); _ptrConn = MACH_PORT_NULL; }
    if (_kbdConn != MACH_PORT_NULL) { IOServiceClose(_kbdConn); _kbdConn = MACH_PORT_NULL; }
    if (_hidService) {
        CFRelease((CFTypeRef)_hidService);
        _hidService = NULL;
    }
}

@end
