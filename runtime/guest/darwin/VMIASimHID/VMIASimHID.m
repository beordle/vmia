// VMIASimHID.m — Virtual SimulatorClientHIDSystemManager bundle for iOS Simulator guests on VMIA.
//
// Loaded dynamically by iOS's SimulatorClient.framework via SIMULATOR_HID_SYSTEM_MANAGER.
// Conforms to SimulatorClientHIDSystemManager so backboardd initializes its HID event system
// cleanly, and bridges VMIA's virtual IOKit VMIAPointer + VMIAKeyboard HID reports into native
// iOS IOHIDEvent digitizer (touch) and keyboard events dispatched to IOHIDEventSystemRef.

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
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;

extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOServiceClose(io_connect_t connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector,
                                         const uint64_t *input, uint32_t inputCnt,
                                         const void *inputStruct, size_t inputStructCnt,
                                         uint64_t *output, uint32_t *outputCnt,
                                         void *outputStruct, size_t *outputStructCnt);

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
    kVMIAHIDOpenSelector        = 1,
    kVMIAHIDCloseSelector       = 2,
    kVMIAHIDGetReportSelector   = 12,
};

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

static io_connect_t vmia_open_hid_client(const char *service_name) {
    CFMutableDictionaryRef match = IOServiceMatching(service_name);
    if (!match) return MACH_PORT_NULL;
    io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, match);
    if (!svc) return MACH_PORT_NULL;
    io_connect_t conn = MACH_PORT_NULL;
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS || conn == MACH_PORT_NULL) return MACH_PORT_NULL;
    uint64_t zero = 0;
    if (IOConnectCallMethod(conn, kVMIAHIDOpenSelector, &zero, 1, NULL, 0, NULL, NULL, NULL, NULL) != KERN_SUCCESS) {
        IOServiceClose(conn);
        return MACH_PORT_NULL;
    }
    return conn;
}

@interface VMIASimHIDManager : NSObject <SimulatorClientHIDSystemManager> {
    IOHIDEventSystemRef _hidService;
    io_connect_t _ptrConn;
    io_connect_t _kbdConn;
    dispatch_queue_t _pollQueue;
    dispatch_source_t _pollTimer;
    fn_CreateDigitizerFingerEvent _createTouch;
    fn_CreateKeyboardEvent _createKey;
    fn_DispatchEvent _dispatchEvent;
    uint8_t _prevButtons;
    uint16_t _prevX;
    uint16_t _prevY;
    uint8_t _prevKeys[6];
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
    _ptrConn = vmia_open_hid_client("VMIAAbsolutePointer");
    _kbdConn = vmia_open_hid_client("VMIAKeyboard");

    vmia_hid_log("VMIASimHID: initialized IOHIDEventSystemRef=%p pid=%d ptr=%u kbd=%u touch_fn=%p key_fn=%p dispatch_fn=%p\n",
                 (void *)hidService, (int)getpid(), _ptrConn, _kbdConn,
                 (void *)_createTouch, (void *)_createKey, (void *)_dispatchEvent);

    if (_hidService && _dispatchEvent && (_ptrConn != MACH_PORT_NULL || _kbdConn != MACH_PORT_NULL)) {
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

- (void)pollHostHID {
    if (!_hidService || !_dispatchEvent) return;
    uint64_t get_args[3] = {0, 0, 0};

    if (_ptrConn != MACH_PORT_NULL && _createTouch) {
        uint8_t report[7] = {0};
        size_t out_sz = sizeof(report);
        if (IOConnectCallMethod(_ptrConn, kVMIAHIDGetReportSelector, get_args, 3,
                                NULL, 0, NULL, NULL, report, &out_sz) == KERN_SUCCESS && out_sz >= 5) {
            uint8_t buttons = report[0] & 1u;
            uint16_t rx = (uint16_t)report[1] | ((uint16_t)report[2] << 8);
            uint16_t ry = (uint16_t)report[3] | ((uint16_t)report[4] << 8);
            if (buttons != _prevButtons || (buttons && (rx != _prevX || ry != _prevY))) {
                uint32_t mask = 0;
                if (buttons != _prevButtons) mask |= kVMIADigitizerEventRange | kVMIADigitizerEventTouch;
                if (rx != _prevX || ry != _prevY || buttons) mask |= kVMIADigitizerEventPosition;
                double nx = (double)rx / 32767.0;
                double ny = (double)ry / 32767.0;
                if (nx < 0.0) nx = 0.0; else if (nx > 1.0) nx = 1.0;
                if (ny < 0.0) ny = 0.0; else if (ny > 1.0) ny = 1.0;
                IOHIDEventRef ev = _createTouch(kCFAllocatorDefault, mach_absolute_time(),
                                                1, 1, mask, nx, ny, 0.0, buttons ? 1.0 : 0.0, 0.0,
                                                buttons ? true : false, buttons ? true : false, 0);
                if (ev) {
                    _dispatchEvent(_hidService, ev);
                    CFRelease(ev);
                }
                _prevButtons = buttons;
                _prevX = rx;
                _prevY = ry;
            }
        }
    }

    if (_kbdConn != MACH_PORT_NULL && _createKey) {
        uint8_t report[8] = {0};
        size_t out_sz = sizeof(report);
        if (IOConnectCallMethod(_kbdConn, kVMIAHIDGetReportSelector, get_args, 3,
                                NULL, 0, NULL, NULL, report, &out_sz) == KERN_SUCCESS && out_sz >= 8) {
            const uint8_t *cur = report + 2;
            uint64_t ts = mach_absolute_time();
            // Key releases (present in _prevKeys, absent in cur)
            for (int i = 0; i < 6; ++i) {
                uint8_t k = _prevKeys[i];
                if (!k) continue;
                int still = 0;
                for (int j = 0; j < 6; ++j) if (cur[j] == k) { still = 1; break; }
                if (!still) {
                    IOHIDEventRef ev = _createKey(kCFAllocatorDefault, ts, 0x07, k, false, 0);
                    if (ev) { _dispatchEvent(_hidService, ev); CFRelease(ev); }
                }
            }
            // Key presses (present in cur, absent in _prevKeys)
            for (int i = 0; i < 6; ++i) {
                uint8_t k = cur[i];
                if (!k) continue;
                int had = 0;
                for (int j = 0; j < 6; ++j) if (_prevKeys[j] == k) { had = 1; break; }
                if (!had) {
                    IOHIDEventRef ev = _createKey(kCFAllocatorDefault, ts, 0x07, k, true, 0);
                    if (ev) { _dispatchEvent(_hidService, ev); CFRelease(ev); }
                }
            }
            memcpy(_prevKeys, cur, 6);
        }
    }
}

- (void)dealloc {
    if (_pollTimer) {
        dispatch_source_cancel(_pollTimer);
        _pollTimer = nil;
    }
    if (_ptrConn != MACH_PORT_NULL) { IOServiceClose(_ptrConn); _ptrConn = MACH_PORT_NULL; }
    if (_kbdConn != MACH_PORT_NULL) { IOServiceClose(_kbdConn); _kbdConn = MACH_PORT_NULL; }
    if (_hidService) {
        CFRelease((CFTypeRef)_hidService);
        _hidService = NULL;
    }
}

@end
