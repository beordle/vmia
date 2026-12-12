// Run standalone or as a launchd_sim job with a second process reading the same pixels.
#import <CoreGraphics/CoreGraphics.h>
#import <Foundation/Foundation.h>
#import <IOSurface/IOSurfaceRef.h>
#include <dlfcn.h>
#include <errno.h>
#include <limits.h>
#include <mach/mach_time.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>

extern char **environ;

enum { frame_count = 5 };

static uint32_t pixel(int x, int y, int frame) {
    // Tag each region independently so a partially updated frame also fails.
    static const uint32_t colors[frame_count] = {
        0xffff0000, 0xff00ff00, 0xff0000ff, 0xffffffff, 0xff000000
    };
    static const int centers[][2] = {{40, 36}, {46, 208}, {160, 330}, {110, 602}};
    for (size_t i = 0; i < sizeof(centers) / sizeof(centers[0]); ++i) {
        if (abs(x - centers[i][0]) < 8 && abs(y - centers[i][1]) < 8)
            return colors[(frame + i) % frame_count];
    }
    return 0xff004488U + ((x / 2) << 16) + (y / 4) * 256;
}

static bool valid_layout(IOSurfaceRef surface) {
    return surface && IOSurfaceGetWidth(surface) == 320 && IOSurfaceGetHeight(surface) == 640 &&
           IOSurfaceGetBytesPerRow(surface) >= 320 * 4 &&
           IOSurfaceGetAllocSize(surface) >= IOSurfaceGetBytesPerRow(surface) * 640;
}

static int check_reader(uint32_t sid) {
    IOSurfaceRef surface = IOSurfaceLookup(sid);
    if (!valid_layout(surface) || IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) return 6;
    const uint8_t *bytes = IOSurfaceGetBaseAddress(surface);
    if (!bytes) return 7;
    for (int y = 0; y < 640; ++y) {
        const uint32_t *row = (const uint32_t *)(bytes + y * IOSurfaceGetBytesPerRow(surface));
        for (int x = 0; x < 320; ++x)
            if (row[x] != pixel(x, y, 0)) return 8;
    }
    IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL);
    CFRelease(surface);
    return 0;
}

static int run_reader(char *path, IOSurfaceRef surface) {
    char sid[16];
    snprintf(sid, sizeof(sid), "%u", IOSurfaceGetID(surface));
    char *args[] = {path, "read", sid, NULL};
    pid_t child;
    if (posix_spawn(&child, path, NULL, NULL, args, environ)) return 9;
    int status;
    if (waitpid(child, &status, 0) != child || !WIFEXITED(status)) return 10;
    return WEXITSTATUS(status);
}

typedef void (^SwapCallback)(CFErrorRef, const void *, uint64_t, uint64_t, void *);
static char queue_key;
static unsigned context_tag;

// Read at the offsets used by SimDisplay, independently of the provider's struct.
static bool check_mode(void *library, uint32_t *format) {
    void *(*connect)(CFAllocatorRef, CFStringRef) = dlsym(library, "SFBConnectionCreate");
    CFArrayRef (*displays)(void *, CFErrorRef *) = dlsym(library, "SFBConnectionCopyDisplays");
    void (*get_mode)(void *, void *) = dlsym(library, "SFBDisplayGetCurrentMode");
    if (!connect || !displays || !get_mode) return false;
    void *connection = connect(NULL, CFSTR("test"));
    if (!connection) return false;
    CFArrayRef list = displays(connection, NULL);
    CFRelease(connection);
    if (!list) return false;
    uint32_t mode[9] = {0};
    if (CFArrayGetCount(list) == 1) get_mode((void *)CFArrayGetValueAtIndex(list, 0), mode);
    CFRelease(list);
    *format = mode[5];
    return mode[1] == 320 && mode[2] == 640 && mode[3] == 2 &&
           mode[5] == 0x42475241 && mode[6] == 1 && mode[7] == 6000;
}

// The swap callback precedes Cocoa's atomic PNG write. Consume that file
// before reusing the surface so one capture cannot acknowledge two frames.
static bool collect_frame(const char *path, int frame) {
    char saved[PATH_MAX];
    int n = snprintf(saved, sizeof(saved), "%s.%d.png", path, frame);
    if (n < 0 || (size_t)n >= sizeof(saved)) return false;
    for (int i = 0; i < 200; ++i) {
        if (!rename(path, saved)) return true;
        if (errno != ENOENT) break;
        usleep(50000);
    }
    fprintf(stderr, "framebuffer: capture %d: %s\n", frame, strerror(errno));
    return false;
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 3 && !strcmp(argv[1], "read")) return check_reader((uint32_t)strtoul(argv[2], NULL, 10));
        if (argc != 3 && argc != 4) return 1;
        setenv("SIMULATOR_MAINSCREEN_WIDTH", "320", 1);
        setenv("SIMULATOR_MAINSCREEN_HEIGHT", "640", 1);
        setenv("SIMULATOR_MAINSCREEN_SCALE", "2.000000", 1);
        void *library = dlopen(argv[1], RTLD_NOW);
        if (!library) {
            fprintf(stderr, "framebuffer: %s\n", dlerror());
            return 2;
        }
        void *(*create)(void *, CGSize, uint32_t, CFDictionaryRef, CFErrorRef *) =
            dlsym(library, "SFBDisplayCreateSwapchain");
        bool (*begin)(void *, uint64_t, CFErrorRef *) = dlsym(library, "SFBSwapchainSwapBegin");
        bool (*add)(void *, IOSurfaceRef, CGRect, CGRect, uint64_t, void *, CFErrorRef *) =
            dlsym(library, "SFBSwapchainSwapAddSurface");
        bool (*submit)(void *, CFErrorRef *) = dlsym(library, "SFBSwapchainSwapSubmit");
        void (*set_callback)(void *, void *, dispatch_queue_t, SwapCallback) =
            dlsym(library, "SFBSwapchainSwapSetCallback");
        if (!create || !begin || !add || !submit || !set_callback) return 3;
        uint32_t format;
        if (!check_mode(library, &format)) return 11;
        void *chain = create(NULL, CGSizeMake(320, 640), 0, NULL, NULL);
        NSDictionary *props = @{@"IOSurfaceWidth": @320, @"IOSurfaceHeight": @640,
                                 @"IOSurfaceBytesPerElement": @4, @"IOSurfacePixelFormat": @(format)};
        IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)props);
        if (!valid_layout(surface)) return 4;
        dispatch_queue_t queue = dispatch_queue_create("test.swap", DISPATCH_QUEUE_SERIAL);
        dispatch_queue_set_specific(queue, &queue_key, &queue_key, NULL);
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        for (int frame = 0; frame < frame_count; ++frame) {
            if (IOSurfaceLock(surface, 0, NULL)) return 4;
            uint8_t *pixels = IOSurfaceGetBaseAddress(surface);
            if (!pixels) return 4;
            for (int y = 0; y < 640; ++y) {
                uint32_t *row = (uint32_t *)(pixels + y * IOSurfaceGetBytesPerRow(surface));
                for (int x = 0; x < 320; ++x) row[x] = pixel(x, y, frame);
            }
            if (IOSurfaceUnlock(surface, 0, NULL)) return 4;
            if (frame == 0 && argc == 4) {
                int result = run_reader(argv[3], surface);
                if (result) return result;
            }
            __block bool completed = false;
            uint64_t start = mach_absolute_time();
            if (!begin(chain, start, NULL) || !add(chain, surface, CGRectZero, CGRectZero, 0, NULL, NULL)) return 5;
            set_callback(chain, &context_tag, queue,
                         ^(CFErrorRef error, const void *swap, uint64_t first, uint64_t last, void *context) {
                completed = !error && swap == chain && context == &context_tag && first == start &&
                            last >= first && dispatch_get_specific(&queue_key) == &queue_key;
                dispatch_semaphore_signal(done);
            });
            if (!submit(chain, NULL)) return 5;
            if (dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 5 * NSEC_PER_SEC)) ||
                !completed) return 12;
            if (!collect_frame(argv[2], frame)) return 13;
        }
        CFRelease(surface);
        CFRelease(chain);
        return 0;
    }
}
