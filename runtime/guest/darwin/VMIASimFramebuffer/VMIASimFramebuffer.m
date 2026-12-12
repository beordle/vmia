// VMIASimFramebuffer.m — Virtual SimFramebuffer.framework for iOS Simulator guests on VMIA.
//
// Loaded dynamically by iOS's SimFramebufferClient.framework via SIMULATOR_FRAMEBUFFER_FRAMEWORK.
// Exposes a virtual main display to QuartzCore (CAWindowServer / SimDisplay in backboardd) and
// forwards submitted IOSurface frames directly to VMIA's IOMobileFramebuffer (VMIAFramebuffer)
// IOKit user client so host Cocoa display renders iOS SpringBoard / UIKit zero-copy.

#import <CoreFoundation/CoreFoundation.h>
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#import <dispatch/dispatch.h>
#import <mach/mach.h>
#import <mach/mach_time.h>
#import <stddef.h>
#import <stdint.h>
#import <stdio.h>
#import <stdlib.h>
#import <string.h>

// IOKit C entrypoints (linked from IOKit.framework; iOS Simulator headers omit IOKitLib.h).
typedef mach_port_t io_object_t;
typedef io_object_t io_service_t;
typedef io_object_t io_connect_t;
extern CFMutableDictionaryRef IOServiceMatching(const char *name);
extern io_service_t IOServiceGetMatchingService(mach_port_t mainPort, CFDictionaryRef matching);
extern kern_return_t IOServiceOpen(io_service_t service, task_port_t owningTask, uint32_t type, io_connect_t *connect);
extern kern_return_t IOObjectRelease(io_object_t object);
extern kern_return_t IOConnectCallMethod(mach_port_t connection, uint32_t selector,
                                         const uint64_t *input, uint32_t inputCnt,
                                         const void *inputStruct, size_t inputStructCnt,
                                         uint64_t *output, uint32_t *outputCnt,
                                         void *outputStruct, size_t *outputStructCnt);
extern CFDataRef IOCFSerialize(CFTypeRef object, CFOptionFlags options);
enum { kVMIACreateBinarySerialize = 1 };

#pragma pack(push, 4)
typedef struct {
    uint64_t pixels, control, state;
    uint32_t id, flags;
    uint64_t size, width, height, bytes_per_row, reserved;
    uint32_t pixel_format, format_flags;
    uint8_t tail[3176 - 80];
} VMIASurfaceInfo;
#pragma pack(pop)
_Static_assert(sizeof(VMIASurfaceInfo) == 3176, "VMIASurfaceInfo must be 3176 bytes");

// iOS 26.1 SimDisplay allocates its surfaces using the mode, before asking
// the swapchain to present anything. An unknown FourCC leaves its bounds empty.
enum { SFB_PIXEL_FORMAT = 'BGRA', SFB_COLOR_SPACE = 1 };
typedef struct __attribute__((packed)) {
    uint32_t mode_id;
    uint32_t width;
    uint32_t height;
    uint32_t preferred_ui_scale;
    uint32_t reserved0;
    uint32_t pixel_format;
    uint32_t color_space;
    uint32_t refresh_rate_centihertz; // offset +28: e.g. 6000 for 60.00 Hz
    uint8_t is_preferred;             // offset +32
    uint8_t reserved1;                // offset +33
    uint8_t is_native;                // offset +34
} SFBDisplayMode;

_Static_assert(offsetof(SFBDisplayMode, pixel_format) == 20, "SFB mode FourCC");
_Static_assert(offsetof(SFBDisplayMode, color_space) == 24, "SFB mode color space");
_Static_assert(sizeof(SFBDisplayMode) == 35, "SFBDisplayMode must be 35 bytes packed");

typedef void (^SFBSwapCallback)(CFErrorRef error, const void *swapchain, uint64_t a, uint64_t b, void *context);

// ---- VMIAFramebuffer IOKit scanout bridge ---------------------------------------------------------

static io_connect_t g_fb_connect = MACH_PORT_NULL;
static io_connect_t g_surf_connect = MACH_PORT_NULL;
static dispatch_once_t g_fb_once;
static uint64_t g_presented_frames = 0;
static uint32_t g_scanout_id = 0;
static uint8_t *g_scanout_pixels = NULL;
static uint32_t g_scanout_w = 0, g_scanout_h = 0, g_scanout_bpr = 0;
static uint32_t g_fb_w = 0, g_fb_h = 0;

static void vmia_sfb_log(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void vmia_sfb_log(const char *fmt, ...) {
    char path[512];
    const char *log_root = getenv("SIMULATOR_LOG_ROOT");
    if (log_root && *log_root)
        snprintf(path, sizeof(path), "%s/sfb.log", log_root);
    else
        snprintf(path, sizeof(path), "/tmp/vmia-ios-sfb.log");
    FILE *f = fopen(path, "a");
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fclose(f);
}

__attribute__((constructor))
static void vmia_sfb_ctor(void) {
    vmia_sfb_log("VMIASimFramebuffer: loaded in pid=%d\n", (int)getpid());
}

static io_connect_t vmia_fb_connect(void) {
    dispatch_once(&g_fb_once, ^{
        CFMutableDictionaryRef match = IOServiceMatching("IOMobileFramebuffer");
        if (!match) return;
        io_service_t svc = IOServiceGetMatchingService(MACH_PORT_NULL, match);
        if (!svc) {
            match = IOServiceMatching("VMIAFramebuffer");
            if (match) svc = IOServiceGetMatchingService(MACH_PORT_NULL, match);
        }
        if (svc) {
            io_connect_t conn = MACH_PORT_NULL;
            kern_return_t kr = IOServiceOpen(svc, mach_task_self(), 0, &conn);
            IOObjectRelease(svc);
            if (kr == KERN_SUCCESS) {
                g_fb_connect = conn;
                uint64_t dims[2] = {0, 0};
                uint32_t out_cnt = 2;
                if (IOConnectCallMethod(conn, 8 /* DARWIN_FRAMEBUFFER_GET_DISPLAY_SIZE */,
                                        NULL, 0, NULL, 0, dims, &out_cnt, NULL, NULL) == KERN_SUCCESS &&
                    dims[0] >= 320 && dims[1] >= 240) {
                    g_fb_w = (uint32_t)dims[0];
                    g_fb_h = (uint32_t)dims[1];
                }
                vmia_sfb_log("VMIASimFramebuffer: opened VMIAFramebuffer IOKit client=%u display=%ux%u\n",
                             conn, g_fb_w, g_fb_h);
            } else {
                vmia_sfb_log("VMIASimFramebuffer: IOServiceOpen failed kr=%#x\n", kr);
            }
        } else {
            vmia_sfb_log("VMIASimFramebuffer: IOMobileFramebuffer service not found\n");
        }
        CFMutableDictionaryRef smatch = IOServiceMatching("IOSurfaceRoot");
        if (smatch) {
            io_service_t ssvc = IOServiceGetMatchingService(MACH_PORT_NULL, smatch);
            if (ssvc) {
                io_connect_t sconn = MACH_PORT_NULL;
                if (IOServiceOpen(ssvc, mach_task_self(), 0, &sconn) == KERN_SUCCESS)
                    g_surf_connect = sconn;
                IOObjectRelease(ssvc);
            }
        }
    });
    return g_fb_connect;
}

static uint32_t vmia_ensure_scanout_surface(size_t w, size_t h) {
    if (g_scanout_id && g_scanout_w == w && g_scanout_h == h && g_scanout_pixels)
        return g_scanout_id;
    if (g_surf_connect == MACH_PORT_NULL || w == 0 || h == 0) return 0;
    size_t bpr = ((w * 4u) + 127u) & ~127u;
    size_t alloc_sz = bpr * h;
    NSDictionary *props = @{
        @"IOSurfaceWidth": @((uint32_t)w),
        @"IOSurfaceHeight": @((uint32_t)h),
        @"IOSurfaceBytesPerElement": @(4),
        @"IOSurfaceBytesPerRow": @((uint32_t)bpr),
        @"IOSurfaceAllocSize": @((uint32_t)alloc_sz),
        @"IOSurfacePixelFormat": @((uint32_t)SFB_PIXEL_FORMAT),
    };
    CFDataRef serialized = IOCFSerialize((__bridge CFDictionaryRef)props, kVMIACreateBinarySerialize);
    if (!serialized) return 0;
    uint64_t scalar = 0;
    VMIASurfaceInfo info;
    memset(&info, 0, sizeof(info));
    size_t out_sz = sizeof(info);
    kern_return_t kr = IOConnectCallMethod(g_surf_connect, 0 /* DARWIN_SURFACE_CREATE */,
                                           &scalar, 1,
                                           CFDataGetBytePtr(serialized), (size_t)CFDataGetLength(serialized),
                                           NULL, NULL, &info, &out_sz);
    CFRelease(serialized);
    if (kr == KERN_SUCCESS && info.id != 0 && info.pixels != 0) {
        g_scanout_id = info.id;
        g_scanout_pixels = (uint8_t *)(uintptr_t)info.pixels;
        g_scanout_w = (uint32_t)info.width;
        g_scanout_h = (uint32_t)info.height;
        g_scanout_bpr = (uint32_t)info.bytes_per_row;
        vmia_sfb_log("VMIASimFramebuffer: created VMIA scanout surface id=%u %ux%u bpr=%u va=%p\n",
                     g_scanout_id, g_scanout_w, g_scanout_h, g_scanout_bpr, (void *)g_scanout_pixels);
        return g_scanout_id;
    }
    vmia_sfb_log("VMIASimFramebuffer: IOSurfaceRoot create failed kr=%#x\n", kr);
    return 0;
}

static void vmia_fb_present_surface(IOSurfaceRef surface) {
    if (!surface) return;
    uint32_t sid = IOSurfaceGetID(surface);
    size_t w = IOSurfaceGetWidth(surface);
    size_t h = IOSurfaceGetHeight(surface);
    io_connect_t conn = vmia_fb_connect();
    uint32_t target_w = g_fb_w ? g_fb_w : (uint32_t)w;
    uint32_t target_h = g_fb_h ? g_fb_h : (uint32_t)h;
    uint32_t present_sid = sid;
    uint32_t ks = vmia_ensure_scanout_surface(target_w, target_h);
    if (ks != 0 && g_scanout_pixels && w > 0 && h > 0) {
        if (IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL) == KERN_SUCCESS) {
            const uint8_t *src = (const uint8_t *)IOSurfaceGetBaseAddress(surface);
            size_t src_bpr = IOSurfaceGetBytesPerRow(surface);
            if (src) {
                if (w == g_scanout_w && h == g_scanout_h) {
                    size_t copy_row = w * 4u;
                    if (copy_row > src_bpr) copy_row = src_bpr;
                    if (copy_row > g_scanout_bpr) copy_row = g_scanout_bpr;
                    for (size_t y = 0; y < h; ++y)
                        memcpy(g_scanout_pixels + y * g_scanout_bpr, src + y * src_bpr, copy_row);
                } else {
                    // Aspect-fit letterbox/pillarbox scaling from iOS portrait frame into host scanout.
                    memset(g_scanout_pixels, 0, (size_t)g_scanout_bpr * g_scanout_h);
                    double sx = (double)g_scanout_w / (double)w;
                    double sy = (double)g_scanout_h / (double)h;
                    double scale = sx < sy ? sx : sy;
                    uint32_t dst_w = (uint32_t)((double)w * scale);
                    uint32_t dst_h = (uint32_t)((double)h * scale);
                    if (dst_w > g_scanout_w) dst_w = g_scanout_w;
                    if (dst_h > g_scanout_h) dst_h = g_scanout_h;
                    uint32_t off_x = (g_scanout_w - dst_w) / 2u;
                    uint32_t off_y = (g_scanout_h - dst_h) / 2u;
                    for (uint32_t dy = 0; dy < dst_h; ++dy) {
                        size_t sy_idx = (size_t)((uint64_t)dy * h / dst_h);
                        const uint32_t *srow = (const uint32_t *)(src + sy_idx * src_bpr);
                        uint32_t *drow = (uint32_t *)(g_scanout_pixels + (off_y + dy) * g_scanout_bpr) + off_x;
                        for (uint32_t dx = 0; dx < dst_w; ++dx) {
                            size_t sx_idx = (size_t)((uint64_t)dx * w / dst_w);
                            drow[dx] = srow[sx_idx];
                        }
                    }
                }
            }
            IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
            present_sid = ks;
        }
    }
    kern_return_t kr_begin = -1, kr_end = -1;
    if (conn != MACH_PORT_NULL && present_sid != 0) {
        uint64_t swap_id = 0;
        uint32_t out_cnt = 1;
        kr_begin = IOConnectCallMethod(conn, 4 /* DARWIN_FRAMEBUFFER_SWAP_BEGIN */,
                                       NULL, 0, NULL, 0, &swap_id, &out_cnt, NULL, NULL);
        if (kr_begin == KERN_SUCCESS && swap_id != 0) {
            uint8_t record[0x548];
            memset(record, 0, sizeof(record));
            uint32_t swap32 = (uint32_t)swap_id;
            memcpy(record + 0x98, &swap32, sizeof(swap32));
            memcpy(record + 0x9c, &present_sid, sizeof(present_sid));
            kr_end = IOConnectCallMethod(conn, 5 /* DARWIN_FRAMEBUFFER_SWAP_END */,
                                         NULL, 0, record, sizeof(record), NULL, NULL, NULL, NULL);
        }
    }
    ++g_presented_frames;
    if (g_presented_frames <= 5 || (g_presented_frames % 60) == 0) {
        vmia_sfb_log("VMIASimFramebuffer: frame #%llu sid=%u->%u %zux%zu kr_begin=%#x kr_end=%#x\n",
                     (unsigned long long)g_presented_frames, sid, present_sid, w, h, kr_begin, kr_end);
    }
}

static void vmia_screen_dims(uint32_t *out_w, uint32_t *out_h, uint32_t *out_ppi) {
    uint32_t w = 1179, h = 2556, ppi = 460;
    const char *ew = getenv("SIMULATOR_MAINSCREEN_WIDTH");
    const char *eh = getenv("SIMULATOR_MAINSCREEN_HEIGHT");
    const char *ep = getenv("SIMULATOR_MAINSCREEN_PITCH");
    if (ew && atoi(ew) >= 320 && atoi(ew) <= 8192) w = (uint32_t)atoi(ew);
    if (eh && atoi(eh) >= 320 && atoi(eh) <= 8192) h = (uint32_t)atoi(eh);
    if (ep && atoi(ep) >= 72 && atoi(ep) <= 1000) ppi = (uint32_t)atoi(ep);
    if (out_w) *out_w = w;
    if (out_h) *out_h = h;
    if (out_ppi) *out_ppi = ppi;
}

// ---- CoreFoundation-bridged SFB objects -----------------------------------------------------------

@interface VMIASFBDisplay : NSObject
@property (nonatomic, assign) uint64_t connectionID;
@property (nonatomic, assign) uint64_t displayID;
@property (nonatomic, copy) NSString *name;
@property (nonatomic, copy) NSString *uid;
@property (nonatomic, assign) uint32_t width;
@property (nonatomic, assign) uint32_t height;
@property (nonatomic, assign) uint32_t ppi;
@property (nonatomic, assign) uint32_t powerState;
@property (nonatomic, assign) double brightness;
@end

@implementation VMIASFBDisplay
@end

@interface VMIASFBConnection : NSObject
@property (nonatomic, assign) uint64_t connectionID;
@property (nonatomic, strong) VMIASFBDisplay *mainDisplay;
@property (nonatomic, strong) dispatch_queue_t updateQueue;
@property (nonatomic, copy) id updateHandler;
@end

@implementation VMIASFBConnection
@end

@interface VMIASFBSwapchain : NSObject
@property (nonatomic, assign) uint64_t swapchainID;
@property (nonatomic, assign) uint64_t connectionID;
@property (nonatomic, assign) uint64_t displayID;
@property (nonatomic, assign) CGSize framebufferSize;
@property (nonatomic, assign) uint32_t presentationMode;
@property (nonatomic, assign) BOOL inSwap;
@property (nonatomic, assign) uint64_t swapTimestamp;
@property (nonatomic, assign) IOSurfaceRef pendingSurface;
@property (nonatomic, strong) dispatch_queue_t callbackQueue;
@property (nonatomic, assign) void *callbackContext;
@property (nonatomic, copy) SFBSwapCallback callbackBlock;
@end

@implementation VMIASFBSwapchain
- (void)dealloc {
    if (_pendingSurface) {
        CFRelease(_pendingSurface);
        _pendingSurface = NULL;
    }
}
@end

static uint64_t g_next_id = 1;

// ---- Exported SimFramebuffer C API ----------------------------------------------------------------

__attribute__((visibility("default")))
const CFStringRef SFBDisplayOptionKeyApplyMask = CFSTR("SFBDisplayOptionKeyApplyMask");

__attribute__((visibility("default")))
const CFStringRef SFBDisplayOptionKeyMaskPath = CFSTR("SFBDisplayOptionKeyMaskPath");

__attribute__((visibility("default")))
const char *simFramebufferGetStructName(uint64_t which) {
    (void)which;
    return "VMIASimFramebuffer";
}

// Connection API
__attribute__((visibility("default")))
CFTypeID SFBConnectionGetTypeID(void) {
    return (CFTypeID)0x53464243;
}

__attribute__((visibility("default")))
void *SFBConnectionCreate(CFAllocatorRef allocator, CFStringRef name) {
    (void)allocator;
    VMIASFBConnection *conn = [[VMIASFBConnection alloc] init];
    conn.connectionID = __sync_fetch_and_add(&g_next_id, 1);
    uint32_t w = 0, h = 0, ppi = 0;
    vmia_screen_dims(&w, &h, &ppi);
    VMIASFBDisplay *disp = [[VMIASFBDisplay alloc] init];
    disp.connectionID = conn.connectionID;
    disp.displayID = 1;
    disp.name = @"LCD";
    disp.uid = @"MainDisplay";
    disp.width = w;
    disp.height = h;
    disp.ppi = ppi;
    disp.powerState = 1;
    disp.brightness = 1.0;
    conn.mainDisplay = disp;
    vmia_sfb_log("VMIASimFramebuffer: SFBConnectionCreate(%s) -> %ux%u @%uppi\n",
                 name ? [(__bridge NSString *)name UTF8String] : "(null)", w, h, ppi);
    return (void *)CFBridgingRetain(conn);
}

__attribute__((visibility("default")))
bool SFBConnectionConnect(void *connection, CFErrorRef *outError) {
    (void)connection;
    if (outError) *outError = NULL;
    vmia_sfb_log("VMIASimFramebuffer: SFBConnectionConnect -> true\n");
    return true;
}

__attribute__((visibility("default")))
uint64_t SFBConnectionGetID(void *connection) {
    VMIASFBConnection *conn = (__bridge VMIASFBConnection *)connection;
    return conn ? conn.connectionID : 0;
}

__attribute__((visibility("default")))
CFArrayRef SFBConnectionCopyDisplays(void *connection, CFErrorRef *outError) {
    if (outError) *outError = NULL;
    VMIASFBConnection *conn = (__bridge VMIASFBConnection *)connection;
    if (!conn || !conn.mainDisplay) return NULL;
    NSArray *arr = @[conn.mainDisplay];
    return (CFArrayRef)CFBridgingRetain(arr);
}

__attribute__((visibility("default")))
void *SFBConnectionCopyDisplay(void *connection, uint64_t displayID, CFErrorRef *outError) {
    if (outError) *outError = NULL;
    VMIASFBConnection *conn = (__bridge VMIASFBConnection *)connection;
    if (!conn || !conn.mainDisplay || (displayID != 0 && displayID != conn.mainDisplay.displayID)) return NULL;
    return (void *)CFBridgingRetain(conn.mainDisplay);
}

__attribute__((visibility("default")))
void *SFBConnectionCopyDisplayByUID(void *connection, CFStringRef uid) {
    VMIASFBConnection *conn = (__bridge VMIASFBConnection *)connection;
    if (!conn || !conn.mainDisplay) return NULL;
    (void)uid;
    return (void *)CFBridgingRetain(conn.mainDisplay);
}

__attribute__((visibility("default")))
void SFBConnectionSetDisplayConnectedHandler(void *connection, dispatch_queue_t queue, id handler) {
    (void)connection; (void)queue; (void)handler;
}

__attribute__((visibility("default")))
void SFBConnectionSetDisplayDisconnectedHandler(void *connection, dispatch_queue_t queue, id handler) {
    (void)connection; (void)queue; (void)handler;
}

__attribute__((visibility("default")))
void SFBConnectionSetDisplayUpdatedHandler(void *connection, dispatch_queue_t queue, id handler) {
    VMIASFBConnection *conn = (__bridge VMIASFBConnection *)connection;
    if (!conn) return;
    conn.updateQueue = queue;
    conn.updateHandler = handler;
}

__attribute__((visibility("default")))
void *SFBConnectionCreateDisplay(void *connection, CFDictionaryRef props, CFErrorRef *outError) {
    (void)props;
    return SFBConnectionCopyDisplay(connection, 1, outError);
}

__attribute__((visibility("default")))
bool SFBConnectionRemoveDisplay(void *connection, uint64_t displayID, CFErrorRef *outError) {
    (void)connection; (void)displayID;
    if (outError) *outError = NULL;
    return true;
}

__attribute__((visibility("default")))
bool SFBConnectionUpdateDisplay(void *connection, uint64_t displayID, CFDictionaryRef props, CFErrorRef *outError) {
    (void)connection; (void)displayID; (void)props;
    if (outError) *outError = NULL;
    return true;
}

// Display API
__attribute__((visibility("default")))
CFTypeID SFBDisplayGetTypeID(void) {
    return (CFTypeID)0x53464244;
}

__attribute__((visibility("default")))
uint64_t SFBDisplayGetConnectionID(void *display) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    return d ? d.connectionID : 0;
}

__attribute__((visibility("default")))
uint64_t SFBDisplayGetID(void *display) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    return d ? d.displayID : 0;
}

__attribute__((visibility("default")))
CFStringRef SFBDisplayGetName(void *display) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    return d ? (__bridge CFStringRef)d.name : CFSTR("LCD");
}

__attribute__((visibility("default")))
CFStringRef SFBDisplayGetDisplayUID(void *display) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    return d ? (__bridge CFStringRef)d.uid : CFSTR("MainDisplay");
}

__attribute__((visibility("default")))
CFStringRef SFBDisplayGetMaskPath(void *display) {
    (void)display;
    return NULL;
}

__attribute__((visibility("default")))
uint32_t SFBDisplayGetType(void *display) {
    (void)display;
    return 0; // Primary internal display
}

__attribute__((visibility("default")))
uint32_t SFBDisplayGetDotPitch(void *display) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    return d ? d.ppi : 460;
}

__attribute__((visibility("default")))
uint32_t SFBDisplayGetPowerState(void *display) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    return d ? d.powerState : 1;
}

__attribute__((visibility("default")))
uint64_t SFBDisplayGetFlags(void *display) {
    (void)display;
    return 0;
}

__attribute__((visibility("default")))
uint64_t SFBDisplayGetSupportedSurfaceFlags(void *display) {
    (void)display;
    return 0;
}

__attribute__((visibility("default")))
uint64_t SFBDisplayGetSupportedPresentationModes(void *display) {
    (void)display;
    return 0x7;
}

__attribute__((visibility("default")))
uint32_t SFBDisplayGetMaxLayerCount(void *display) {
    (void)display;
    return 1;
}

__attribute__((visibility("default")))
uint32_t SFBDisplayGetMaxSwapchainCount(void *display) {
    (void)display;
    return 4;
}

__attribute__((visibility("default")))
CGSize SFBDisplayGetDeviceSize(void *display) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    return d ? CGSizeMake((CGFloat)d.width, (CGFloat)d.height) : CGSizeMake(1179.0, 2556.0);
}

__attribute__((visibility("default")))
CGSize SFBDisplayGetCurrentCanvasSize(void *display) {
    return SFBDisplayGetDeviceSize(display);
}

__attribute__((visibility("default")))
CFIndex SFBDisplayGetCanvasSizeCount(void *display) {
    (void)display;
    return 1;
}

__attribute__((visibility("default")))
CGSize SFBDisplayGetCanvasSize(void *display, CFIndex index) {
    (void)index;
    return SFBDisplayGetDeviceSize(display);
}

__attribute__((visibility("default")))
bool SFBDisplaySetCanvasSize(void *display, CGSize size, CFErrorRef *outError) {
    (void)display; (void)size;
    if (outError) *outError = NULL;
    return true;
}

static void fill_mode(VMIASFBDisplay *d, SFBDisplayMode *out_mode) {
    memset(out_mode, 0, sizeof(*out_mode));
    out_mode->mode_id = 0;
    out_mode->width = d ? d.width : 1179;
    out_mode->height = d ? d.height : 2556;
    const char *scale = getenv("SIMULATOR_MAINSCREEN_SCALE");
    int value = scale ? atoi(scale) : 0;
    out_mode->preferred_ui_scale = value > 0 ? (uint32_t)value : 1;
    out_mode->pixel_format = SFB_PIXEL_FORMAT;
    out_mode->color_space = SFB_COLOR_SPACE;
    out_mode->refresh_rate_centihertz = 6000; // 60.00 Hz
    out_mode->is_preferred = 1;
    out_mode->is_native = 1;
}

__attribute__((visibility("default")))
CFIndex SFBDisplayGetModeCount(void *display) {
    (void)display;
    return 1;
}

__attribute__((visibility("default")))
void SFBDisplayGetMode(void *display, CFIndex index, SFBDisplayMode *out_mode) {
    (void)index;
    if (!out_mode) return;
    fill_mode((__bridge VMIASFBDisplay *)display, out_mode);
}

__attribute__((visibility("default")))
void SFBDisplayGetCurrentMode(void *display, SFBDisplayMode *out_mode) {
    if (!out_mode) return;
    fill_mode((__bridge VMIASFBDisplay *)display, out_mode);
}

__attribute__((visibility("default")))
void SFBDisplayGetPreferredMode(void *display, SFBDisplayMode *out_mode) {
    if (!out_mode) return;
    fill_mode((__bridge VMIASFBDisplay *)display, out_mode);
}

__attribute__((visibility("default")))
bool SFBDisplaySetCurrentMode(void *display, uint32_t mode_id, CFErrorRef *outError) {
    (void)display; (void)mode_id;
    if (outError) *outError = NULL;
    return true;
}

__attribute__((visibility("default")))
bool SFBDisplaySetBacklightState(void *display, uint32_t state, CFErrorRef *outError) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    if (d) d.powerState = state;
    if (outError) *outError = NULL;
    return true;
}

__attribute__((visibility("default")))
bool SFBDisplaySetBrightnessFactor(void *display, double factor, CFErrorRef *outError) {
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    if (d) d.brightness = factor;
    if (outError) *outError = NULL;
    return true;
}

__attribute__((visibility("default")))
bool SFBDisplaySetCurrentUIOrientation(void *display, uint32_t orientation, CFErrorRef *outError) {
    (void)display; (void)orientation;
    if (outError) *outError = NULL;
    return true;
}

__attribute__((visibility("default")))
CFDictionaryRef SFBDisplayGetExtendedProperties(void *display) {
    (void)display;
    return NULL;
}

__attribute__((visibility("default")))
CFArrayRef SFBDisplayCopyExtendedPropertyProtocols(void *display) {
    (void)display;
    return (CFArrayRef)CFBridgingRetain(@[]);
}

// Swapchain API
__attribute__((visibility("default")))
CFTypeID SFBSwapchainGetTypeID(void) {
    return (CFTypeID)0x53464253;
}

__attribute__((visibility("default")))
void *SFBDisplayCreateSwapchain(void *display, CGSize size, uint32_t presentationMode,
                                CFDictionaryRef options, CFErrorRef *outError) {
    (void)options;
    if (outError) *outError = NULL;
    VMIASFBDisplay *d = (__bridge VMIASFBDisplay *)display;
    VMIASFBSwapchain *sc = [[VMIASFBSwapchain alloc] init];
    sc.swapchainID = __sync_fetch_and_add(&g_next_id, 1);
    sc.connectionID = d ? d.connectionID : 0;
    sc.displayID = d ? d.displayID : 1;
    sc.framebufferSize = (size.width > 0 && size.height > 0) ? size : SFBDisplayGetDeviceSize(display);
    sc.presentationMode = presentationMode;
    vmia_sfb_log("VMIASimFramebuffer: SFBDisplayCreateSwapchain %.0fx%.0f mode=%u -> id=%llu\n",
                 sc.framebufferSize.width, sc.framebufferSize.height, presentationMode,
                 (unsigned long long)sc.swapchainID);
    return (void *)CFBridgingRetain(sc);
}

__attribute__((visibility("default")))
uint64_t SFBSwapchainGetID(void *swapchain) {
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    return sc ? sc.swapchainID : 0;
}

__attribute__((visibility("default")))
uint64_t SFBSwapchainGetConnectionID(void *swapchain) {
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    return sc ? sc.connectionID : 0;
}

__attribute__((visibility("default")))
uint64_t SFBSwapchainGetDisplayID(void *swapchain) {
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    return sc ? sc.displayID : 0;
}

__attribute__((visibility("default")))
CGSize SFBSwapchainGetFramebufferSize(void *swapchain) {
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    return sc ? sc.framebufferSize : CGSizeMake(1179.0, 2556.0);
}

__attribute__((visibility("default")))
uint32_t SFBSwapchainGetPixelFormat(void *swapchain) {
    (void)swapchain;
    return SFB_PIXEL_FORMAT;
}

__attribute__((visibility("default")))
uint32_t SFBSwapchainGetColorspace(void *swapchain) {
    (void)swapchain;
    return SFB_COLOR_SPACE;
}

__attribute__((visibility("default")))
uint32_t SFBSwapchainGetPresentationMode(void *swapchain) {
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    return sc ? sc.presentationMode : 2;
}

__attribute__((visibility("default")))
uint32_t SFBSwapchainGetHDRMode(void *swapchain) {
    (void)swapchain;
    return 0;
}

__attribute__((visibility("default")))
uint32_t SFBSwapchainGetMaxSurfacesPerOperation(void *swapchain) {
    (void)swapchain;
    return 1;
}

__attribute__((visibility("default")))
void *SFBSwapchainAcquireSurfaceFence(void *swapchain, IOSurfaceRef surface) {
    (void)swapchain; (void)surface;
    return NULL;
}

__attribute__((visibility("default")))
bool SFBSwapchainSwapBegin(void *swapchain, uint64_t timestamp, CFErrorRef *outError) {
    if (outError) *outError = NULL;
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    if (!sc) return false;
    sc.inSwap = YES;
    sc.swapTimestamp = timestamp;
    if (sc.pendingSurface) {
        CFRelease(sc.pendingSurface);
        sc.pendingSurface = NULL;
    }
    return true;
}

__attribute__((visibility("default")))
bool SFBSwapchainSwapAddSurface(void *swapchain, IOSurfaceRef surface, CGRect srcRect, CGRect dstRect,
                                uint64_t flags, void *fence, CFErrorRef *outError) {
    (void)srcRect; (void)dstRect; (void)flags; (void)fence;
    if (outError) *outError = NULL;
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    if (!sc || !surface) return false;
    if (sc.pendingSurface) CFRelease(sc.pendingSurface);
    sc.pendingSurface = (IOSurfaceRef)CFRetain(surface);
    return true;
}

__attribute__((visibility("default")))
void SFBSwapchainSwapSetCallback(void *swapchain, void *context, dispatch_queue_t queue, SFBSwapCallback callback) {
    // QuartzCore owns the opaque context and consumes it in the completion block.
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    if (!sc) return;
    sc.callbackQueue = queue;
    sc.callbackContext = context;
    sc.callbackBlock = callback;
}

__attribute__((visibility("default")))
bool SFBSwapchainSwapSubmit(void *swapchain, CFErrorRef *outError) {
    if (outError) *outError = NULL;
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    if (!sc) return false;
    uint64_t started = sc.swapTimestamp ?: mach_absolute_time();
    IOSurfaceRef surf = sc.pendingSurface;
    sc.pendingSurface = NULL;
    sc.inSwap = NO;
    if (surf) {
        vmia_fb_present_surface(surf);
        CFRelease(surf);
    }
    SFBSwapCallback cb = sc.callbackBlock;
    dispatch_queue_t q = sc.callbackQueue;
    void *ctx = sc.callbackContext;
    sc.callbackBlock = nil;
    sc.callbackQueue = nil;
    sc.callbackContext = NULL;
    if (cb) {
        uint64_t completed = mach_absolute_time();
        if (completed < started) completed = started;
        if (!q) q = dispatch_get_global_queue(QOS_CLASS_USER_INTERACTIVE, 0);
        dispatch_async(q, ^{
            cb(NULL, (__bridge const void *)sc, started, completed, ctx);
        });
    }
    return true;
}

__attribute__((visibility("default")))
bool SFBSwapchainSwapCancel(void *swapchain, CFErrorRef *outError) {
    if (outError) *outError = NULL;
    VMIASFBSwapchain *sc = (__bridge VMIASFBSwapchain *)swapchain;
    if (!sc) return false;
    if (sc.pendingSurface) {
        CFRelease(sc.pendingSurface);
        sc.pendingSurface = NULL;
    }
    sc.inSwap = NO;
    sc.callbackBlock = nil;
    sc.callbackQueue = nil;
    sc.callbackContext = NULL;
    return true;
}
