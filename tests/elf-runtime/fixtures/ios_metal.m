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

@protocol IconDescriptor
- (void)setName:(NSString *)name;
@end

@protocol SymbolImage <NSObject>
- (CGImageRef)CGImage;
@end

@protocol SymbolResource
+ (id<SymbolResource>)defaultResource;
- (id<IconDescriptor>)descriptor;
- (void)setSymbolName:(NSString *)name;
- (id<SymbolImage>)imageForSize:(CGSize)size scale:(double)scale;
@end

// IconServices returns a wrapper even when the GPU's output never reaches
// its IOSurface. Read the public CGImage pixels after the draw completes.
static int draw_symbol(NSString *name, unsigned char *pixels) {
    Class<SymbolResource> cls = NSClassFromString(@"ISGraphicSymbolResource");
    CHECK(cls && [(Class)cls respondsToSelector:@selector(defaultResource)]);
    id<SymbolResource> resource = [cls defaultResource];
    [resource setSymbolName:name];
    [resource.descriptor setName:name];
    __attribute__((objc_precise_lifetime)) id<SymbolImage> image =
        [resource imageForSize:CGSizeMake(32, 32) scale:2];
    CHECK([image respondsToSelector:@selector(CGImage)]);
    CGImageRef cg = [image CGImage];
    CHECK(cg && CGImageGetWidth(cg) == 64 && CGImageGetHeight(cg) == 64);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CHECK(space);
    CGContextRef ctx = CGBitmapContextCreate(pixels, 64, 64, 8, 64 * 4, space,
                                             (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(space);
    CHECK(ctx);
    CGContextDrawImage(ctx, CGRectMake(0, 0, 64, 64), cg);
    CGContextRelease(ctx);
    unsigned opaque = 0, clear = 0;
    for (size_t i = 3; i < 64 * 64 * 4; i += 4) {
        opaque += pixels[i] > 128;
        clear += pixels[i] == 0;
    }
    printf("IconServices %s: %u pixels above half alpha and %u clear pixels\n", name.UTF8String, opaque, clear);
    CHECK(opaque > 64 && clear > 64);
    return 0;
}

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

        CHECK(dlopen("/System/Library/PrivateFrameworks/IconServices.framework/IconServices", RTLD_NOW));
        unsigned char first[64 * 64 * 4] = {0}, arrow[sizeof(first)] = {0}, repeat[sizeof(first)] = {0};
        CHECK(!draw_symbol(@"gear", first));
        CHECK(!draw_symbol(@"chevron.backward", arrow));
        CHECK(!draw_symbol(@"gear", repeat));
        // Both icons have the same rounded outline. Compare the color data.
        unsigned changed = 0;
        for (size_t i = 0; i < sizeof(first); i += 4)
            changed += first[i + 3] == 255 && arrow[i + 3] == 255 && memcmp(first + i, arrow + i, 3) != 0;
        CHECK(changed > 64);
        CHECK(!memcmp(first, repeat, sizeof(first)));
        printf("IconServices: %u different opaque pixels, repeated gear matched\n", changed);
        return 0;
    }
}
