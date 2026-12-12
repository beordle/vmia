// Check the same CoreUI context used by vector glyph rendering before any
// desktop services start. A non-nil context alone does not prove a render.
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <UIKit/UIKit.h>
#include <dlfcn.h>
#include <stdio.h>
#include <string.h>

@protocol ShapeEffects
+ (CIContext *)sharedCIContext;
@end

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "Simulator Metal failed at %d: %s\n", __LINE__, #expr); return 1; } } while (0)

int main(int argc, char **argv) {
    @autoreleasepool {
        CHECK(argc == 2);
        void *driver = dlopen(argv[1], RTLD_NOW);
        if (!driver) fprintf(stderr, "%s\n", dlerror());
        CHECK(driver);
        int (*register_device)(void) = dlsym(driver, "vmia_sim_metal_register");
        CHECK(register_device && register_device());
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        CHECK(device && [device isKindOfClass:NSClassFromString(@"VMIAMetalDevice")]);
        CHECK(register_device() && MTLCreateSystemDefaultDevice() == device);

        CHECK(dlopen("/System/Library/PrivateFrameworks/CoreUI.framework/CoreUI", RTLD_NOW));
        Class<ShapeEffects> shape = NSClassFromString(@"CUIShapeEffectStack");
        CHECK(shape && [(Class)shape respondsToSelector:@selector(sharedCIContext)]);
        CIContext *context = [shape sharedCIContext];
        CHECK(context);
        CGRect bounds = CGRectMake(0, 0, 4, 4);
        CIImage *image = [[CIImage imageWithColor:[CIColor colorWithRed:1 green:0 blue:0 alpha:1]]
                          imageByCroppingToRect:bounds];
        unsigned char pixels[64];
        memset(pixels, 0x52, sizeof(pixels));
        CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
        CHECK(space);
        [context render:image toBitmap:pixels rowBytes:16 bounds:bounds format:kCIFormatRGBA8 colorSpace:space];
        CGColorSpaceRelease(space);
        for (size_t i = 0; i < sizeof(pixels); i += 4)
            CHECK(pixels[i] == 255 && !pixels[i + 1] && !pixels[i + 2] && pixels[i + 3] == 255);

        // Exercise a real system symbol as well as the constant color kernel.
        UIImage *gear = [UIImage systemImageNamed:@"gear"];
        CHECK(gear);
        unsigned char alpha[32 * 32] = {0};
        CGContextRef mask = CGBitmapContextCreate(alpha, 32, 32, 8, 32, NULL, (CGBitmapInfo)kCGImageAlphaOnly);
        CHECK(mask);
        UIGraphicsPushContext(mask);
        [gear drawInRect:CGRectMake(0, 0, 32, 32)];
        UIGraphicsPopContext();
        CGContextRelease(mask);
        unsigned ink = 0, clear = 0;
        for (size_t i = 0; i < sizeof(alpha); ++i) {
            ink += alpha[i] > 128;
            clear += alpha[i] == 0;
        }
        printf("iOS Simulator: CoreUI rendered 16 red pixels, gear has %u ink and %u clear pixels\n", ink, clear);
        CHECK(ink > 64 && clear > 64 && alpha[16 * 32 + 16] == 0);
        return 0;
    }
}
