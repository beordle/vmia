// Check the same CoreUI context used by vector glyph rendering before any
// desktop services start. A non-nil context alone does not prove a render.
#import <CoreImage/CoreImage.h>
#import <Foundation/Foundation.h>
#import <Metal/Metal.h>
#import <IOSurface/IOSurfaceRef.h>
#import <UIKit/UIKit.h>
#import <UniformTypeIdentifiers/UniformTypeIdentifiers.h>
#import <objc/runtime.h>
#include <dlfcn.h>
#include <stdio.h>
#include <spawn.h>
#include <sys/wait.h>
#include <unistd.h>
#include <stdlib.h>
#include <string.h>

#if VMIA_TEST_SWIFT_ICONS
#import "ios_metal_async.h"
#endif

@protocol ShapeEffects
+ (CIContext *)sharedCIContext;
@end

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "Simulator Metal failed at %d: %s\n", __LINE__, #expr); return 1; } } while (0)

@protocol IconDescriptor
- (void)setName:(NSString *)name;
@end

@protocol SymbolImage <NSObject>
- (CGImageRef)CGImage;
- (BOOL)placeholder;
@end

@protocol SymbolResource
+ (id<SymbolResource>)graphicSymbolResourceWithRecipe:(NSDictionary *)recipe url:(NSURL *)url;
+ (id<SymbolResource>)assetCatalogResourceWithURL:(NSURL *)url imageName:(NSString *)name error:(NSError **)error;
+ (id<SymbolResource>)defaultResource;
- (id<IconDescriptor>)descriptor;
- (void)setSymbolName:(NSString *)name;
- (id<SymbolImage>)imageForSize:(CGSize)size scale:(double)scale;
@end

static int read_square(CGImageRef cg, unsigned char *pixels, size_t side) {
    CHECK(cg && CGImageGetWidth(cg) == side && CGImageGetHeight(cg) == side);
    CGColorSpaceRef space = CGColorSpaceCreateDeviceRGB();
    CHECK(space);
    CGContextRef ctx = CGBitmapContextCreate(pixels, side, side, 8, side * 4, space,
                                             (CGBitmapInfo)kCGImageAlphaPremultipliedLast);
    CGColorSpaceRelease(space);
    CHECK(ctx);
    CGContextDrawImage(ctx, CGRectMake(0, 0, side, side), cg);
    CGContextRelease(ctx);
    return 0;
}

static int read_bitmap(CGImageRef cg, unsigned char *pixels) {
    return read_square(cg, pixels, 64);
}

// IconServices returns a wrapper even when the GPU's output never reaches
// its IOSurface. Read the public CGImage pixels after the draw completes.
static int read_resource(id<SymbolResource> resource, unsigned char *pixels) {
    __attribute__((objc_precise_lifetime)) id<SymbolImage> image =
        [resource imageForSize:CGSizeMake(32, 32) scale:2];
    CHECK([image respondsToSelector:@selector(CGImage)]);
    CGImageRef cg = [image CGImage];
    return read_bitmap(cg, pixels);
}

static int draw_symbol(NSString *name, unsigned char *pixels) {
    Class<SymbolResource> cls = NSClassFromString(@"ISGraphicSymbolResource");
    CHECK(cls && [(Class)cls respondsToSelector:@selector(defaultResource)]);
    id<SymbolResource> resource = [cls defaultResource];
    [resource setSymbolName:name];
    [resource.descriptor setName:name];
    CHECK(!read_resource(resource, pixels));
    unsigned opaque = 0, clear = 0;
    for (size_t i = 3; i < 64 * 64 * 4; i += 4) {
        opaque += pixels[i] > 128;
        clear += pixels[i] == 0;
    }
    fprintf(stderr, "IconServices %s: %u pixels above half alpha and %u clear pixels\n", name.UTF8String, opaque, clear);
    CHECK(opaque > 64 && clear > 64);
    return 0;
}

static int check_icons(void) {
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
    fprintf(stderr, "IconServices: %u different opaque pixels, repeated gear matched\n", changed);
    return 0;
}

#if VMIA_TEST_EARLY_METAL
// ISIcon is a class cluster. The factory resolves the type via IconServices,
// unlike the direct resource test which already has the symbol recipe.
@interface ISIcon : NSObject
- (instancetype)initWithType:(NSString *)type;
- (void)prepareImagesForDescriptors:(NSArray *)descriptors;
- (id<SymbolImage>)imageForDescriptor:(id)descriptor;
- (void)getImageForImageDescriptor:(id)descriptor completion:(void (^)(id<SymbolImage>))completion;
- (id<SymbolImage>)prepareImageForDescriptor:(id)descriptor;
- (CGImageRef)CGImageForDescriptor:(id)descriptor;
@end

@interface ISImageDescriptor : NSObject
- (void)setDrawBorder:(BOOL)border;
- (instancetype)initWithSize:(CGSize)size scale:(CGFloat)scale;
@end

@protocol SettingsApplication <NSObject>
- (NSString *)bundleIdentifier;
- (NSURL *)bundleURL;
@end

@protocol SettingsWorkspace <NSObject>
+ (id<SettingsWorkspace>)defaultWorkspace;
- (NSArray<id<SettingsApplication>> *)allApplications;
@end

// Read the application list *before* type lookup. A log line from lsd
// registering the bundle only indicates progress in a transaction.
static bool settings_registered(void) {
    Class<SettingsWorkspace> cls = NSClassFromString(@"LSApplicationWorkspace");
    if (!cls || ![(Class)cls respondsToSelector:@selector(defaultWorkspace)]) {
        fprintf(stderr, "Missing LSApplicationWorkspace\n");
        return false;
    }
    id<SettingsWorkspace> workspace = [cls defaultWorkspace];
    if (![workspace respondsToSelector:@selector(allApplications)]) {
        fprintf(stderr, "Missing allApplications\n");
        return false;
    }
    NSDate *start = [NSDate date];
    fprintf(stderr, "LS query at %s\n", start.description.UTF8String);
    NSArray *apps = [workspace allApplications];
    for (id<SettingsApplication> app in apps) {
        if (![app respondsToSelector:@selector(bundleIdentifier)] ||
            ![app.bundleIdentifier isEqualToString:@"com.apple.Preferences"]) continue;
        NSURL *url = [app respondsToSelector:@selector(bundleURL)] ? app.bundleURL : nil;
        fprintf(stderr, "LS returned %lu apps after %.2f s. Preferences path %s\n",
                (unsigned long)apps.count, -start.timeIntervalSinceNow, url.path.UTF8String ?: "(nil)");
        return [url.lastPathComponent isEqualToString:@"Preferences.app"];
    }
    fprintf(stderr, "LS returned %lu apps after %.2f s, no Preferences\n",
            (unsigned long)apps.count, -start.timeIntervalSinceNow);
    return false;
}

static int check_agent(bool registered, bool prepare) {
    ISImageDescriptor *desc = [(ISImageDescriptor *)[NSClassFromString(@"ISImageDescriptor") alloc]
                               initWithSize:CGSizeMake(32, 32) scale:2];
    CHECK(desc);
    // 23B86 generates a 38 pt @2x image for this 32 pt request. Preserve
    // the native size and compare the same central 48x48 region in both cases.
    enum { prepared_side = 76 };
    unsigned char first[prepared_side * prepared_side * 4] = {0};
    const unsigned side = prepare ? prepared_side : 64;
    const unsigned inset = (side - 48) / 2;
    unsigned index = 0;
    bool valid = true;
    for (NSString *name in @[@"gear", @"accessibility", @"gear"]) @autoreleasepool {
        NSString *type = [@"com.apple.graphic-icon." stringByAppendingString:name];
        if (registered && index < 2) {
            UTType *declared = [UTType typeWithIdentifier:type];
            fprintf(stderr, "LS type %s declared=%d\n", type.UTF8String, declared.isDeclared);
            // Keep collecting the pixel evidence even for an undeclared type.
            valid &= declared.isDeclared;
        }
        __attribute__((objc_precise_lifetime)) ISIcon *icon =
            [(ISIcon *)[NSClassFromString(@"ISIcon") alloc] initWithType:type];
        CHECK([icon respondsToSelector:@selector(CGImageForDescriptor:)]);
        unsigned char pixels[sizeof(first)] = {0};
        if (prepare) {
            CHECK([icon respondsToSelector:@selector(prepareImageForDescriptor:)]);
            __attribute__((objc_precise_lifetime)) id<SymbolImage> image = [icon prepareImageForDescriptor:desc];
            CHECK([image respondsToSelector:@selector(CGImage)]);
            unsigned char generated[sizeof(first)] = {0};
            CHECK(!read_square([image CGImage], generated, side));
            CHECK(!read_square([icon CGImageForDescriptor:desc], pixels, side));
            CHECK(!memcmp(generated, pixels, sizeof(pixels)));
        } else {
            CHECK(!read_bitmap([icon CGImageForDescriptor:desc], pixels));
        }
        unsigned opaque = 0, colored = 0, changed = 0, low = 255, high = 0, alpha = 0;
        for (unsigned y = inset; y < inset + 48; ++y) {
            for (unsigned x = inset; x < inset + 48; ++x) {
                unsigned offset = 4 * (y * side + x);
                const unsigned char *pixel = pixels + offset;
                changed += memcmp(pixel, first + offset, 4) != 0;
                alpha = MAX(alpha, pixel[3]);
                if (pixel[3] < 230) continue;
                ++opaque;
                low = MIN(low, pixel[1]);
                high = MAX(high, pixel[1]);
                colored += abs(pixel[0] - pixel[2]) > 40;
            }
        }
        fprintf(stderr, "%s %s: peak alpha %u, %u opaque, green span %u, %u colored, %u different from first\n",
                prepare ? "Prepared" : "Agent", name.UTF8String, alpha, opaque, opaque ? high - low : 0,
                colored, index ? changed : 0);
        valid &= opaque >= 1024 && high >= low + 40;
        if (!index) memcpy(first, pixels, sizeof(first));
        else if (index == 1) valid &= colored > 256 && changed > 256;
        else valid &= !memcmp(first, pixels, sizeof(first));
        ++index;
    }
    CHECK(valid);
    return 0;
}

// A default 29 pt descriptor produces the same pixels under another key.
// On 23B86 the Settings list uses the bordered 29 pt @3x variant.
enum { row_side = 87, row_bytes = row_side * row_side * 4 };

static ISImageDescriptor *list_descriptor(void) {
    ISImageDescriptor *desc = [(ISImageDescriptor *)[NSClassFromString(@"ISImageDescriptor") alloc]
                               initWithSize:CGSizeMake(29, 29) scale:3];
    if (![desc respondsToSelector:@selector(setDrawBorder:)]) return nil;
    [desc setDrawBorder:YES];
    return desc;
}

// Exercise the placeholder branch of AsyncIconImage on 23B86. Keep the
// callback's own pixels: an explicit prepare or a later lookup can succeed
// even when the view never received usable image data.
static int check_async_rows(NSString *file) {
    ISImageDescriptor *desc = list_descriptor();
    CHECK(desc && [NSThread isMainThread]);
    NSMutableData *output = [NSMutableData data];
    for (NSString *name in @[@"gear", @"accessibility"]) @autoreleasepool {
        NSString *type = [@"com.apple.graphic-icon." stringByAppendingString:name];
        ISIcon *icon = [(ISIcon *)[NSClassFromString(@"ISIcon") alloc] initWithType:type];
        CHECK([icon respondsToSelector:@selector(imageForDescriptor:)]);
        CHECK([icon respondsToSelector:@selector(getImageForImageDescriptor:completion:)]);
        __attribute__((objc_precise_lifetime)) id<SymbolImage> first = [icon imageForDescriptor:desc];
        CHECK([first respondsToSelector:@selector(placeholder)]);
        fprintf(stderr, "Async %s: %s initial %s, placeholder=%d\n", name.UTF8String,
                object_getClassName(icon), object_getClassName(first), (int)[first placeholder]);
        CHECK([first placeholder]);
#if VMIA_TEST_SWIFT_ICONS
        CHECK([first respondsToSelector:@selector(CGImage)]);
        CGImageRef placeholder = [first CGImage];
        CHECK(placeholder);
        VMIAIconRowRenderer *row = [[VMIAIconRowRenderer alloc] initWithPlaceholder:placeholder];
        unsigned char before[row_bytes] = {0};
        CHECK(!read_square([row initialImage], before, row_side));
        fprintf(stderr, "Async %s: SwiftUI rendered placeholder\n", name.UTF8String);
#endif
        __block id<SymbolImage> result = nil;
        __block BOOL finished = NO;
        NSTimeInterval start = NSProcessInfo.processInfo.systemUptime;
        void (^request)(void (^)(NSObject *)) = ^(void (^deliver)(NSObject *)) {
            dispatch_async(dispatch_get_global_queue(QOS_CLASS_USER_INITIATED, 0), ^{
                @autoreleasepool {
                    [icon getImageForImageDescriptor:desc completion:^(id<SymbolImage> image) {
                        fprintf(stderr, "Async %s: callback %s after %.3fs\n", name.UTF8String,
                                image ? object_getClassName(image) : "nil", NSProcessInfo.processInfo.systemUptime - start);
                        deliver((NSObject *)image);
                    }];
                }
            });
        };
        void (^receive)(NSObject *) = ^(NSObject *image) {
            if (![NSThread isMainThread]) abort();
            result = (id<SymbolImage>)image;
            finished = YES;
            fprintf(stderr, "Async %s: main received %s after %.3fs\n",
                    name.UTF8String, image ? object_getClassName(image) : "nil",
                    NSProcessInfo.processInfo.systemUptime - start);
#if VMIA_TEST_SWIFT_ICONS
            // Use the callback's image in this transaction. A fresh lookup
            // would bypass the state change that the Settings row needs.
            if ([result respondsToSelector:@selector(CGImage)]) {
                CGImageRef delivered = [result CGImage];
                if (delivered) [row updateIcon:delivered];
            }
#endif
        };
#if VMIA_TEST_SWIFT_ICONS
        fprintf(stderr, "Async %s: starting Swift MainActor task\n", name.UTF8String);
        [VMIAIconContinuation load:request completion:receive];
#else
        request(^(NSObject *image) {
            dispatch_async(dispatch_get_main_queue(), ^{ receive(image); });
        });
#endif
        // Pump the main queue even when the completion runs synchronously on
        // the worker. A nil reply and a timeout must remain distinguishable.
        while (!finished && NSProcessInfo.processInfo.systemUptime - start < 30)
            CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.05, true);
        CHECK(finished);
        CHECK([result respondsToSelector:@selector(placeholder)] && ![result placeholder]);
        CHECK([result respondsToSelector:@selector(CGImage)]);
        unsigned char pixels[row_bytes] = {0};
        CHECK(!read_square([result CGImage], pixels, row_side));
#if VMIA_TEST_SWIFT_ICONS
        unsigned char after[row_bytes] = {0};
        CHECK(!read_square([row refreshedImage], after, row_side));
        CHECK(memcmp(before, after, row_bytes) != 0);
        CHECK(memcmp(after, pixels, row_bytes) == 0);
        fprintf(stderr, "Async %s: SwiftUI redrew the delivered pixels\n", name.UTF8String);
#endif
        [output appendBytes:pixels length:row_bytes];
        fprintf(stderr, "Async %s: read %u bytes, original placeholder=%d\n",
                name.UTF8String, (unsigned)row_bytes, (int)[first placeholder]);
    }
    CHECK([output writeToFile:file atomically:NO]);
    return 0;
}

// A writer captures both full bitmaps. A separate reader must match them
// on the first lookup, before any local preparation could mask a cache miss.
static int check_list_rows(NSMutableData *output, NSData *expected) {
    enum { side = row_side, bytes = row_bytes };
    ISImageDescriptor *desc = list_descriptor();
    CHECK(desc);
    NSUInteger offset = 0;
    fprintf(stderr, "List descriptor: %s\n", desc.description.UTF8String);
    unsigned char first[bytes] = {0};
    bool valid = true;
    for (NSString *name in @[@"gear", @"accessibility"]) @autoreleasepool {
        NSString *type = [@"com.apple.graphic-icon." stringByAppendingString:name];
        ISIcon *icon = [(ISIcon *)[NSClassFromString(@"ISIcon") alloc] initWithType:type];
        CHECK([icon respondsToSelector:@selector(imageForDescriptor:)]);
        CHECK([icon respondsToSelector:@selector(prepareImagesForDescriptors:)]);
        id<SymbolImage> original = [icon imageForDescriptor:desc];
        CHECK([original respondsToSelector:@selector(CGImage)]);
        unsigned char before[bytes] = {0}, retained[bytes] = {0}, pixels[bytes] = {0}, fresh[bytes] = {0};
        CHECK(!read_square([original CGImage], before, side));
        if (expected) {
            CHECK(expected.length == 2 * bytes);
            CHECK(!memcmp(before, (const unsigned char *)expected.bytes + offset, bytes));
            offset += bytes;
        } else {
            [icon prepareImagesForDescriptors:@[desc]];
        }
        CHECK(!read_square([original CGImage], retained, side));
        __attribute__((objc_precise_lifetime)) id<SymbolImage> reread = [icon imageForDescriptor:desc];
        CHECK([reread respondsToSelector:@selector(CGImage)]);
        CHECK(!read_square([reread CGImage], pixels, side));
        __attribute__((objc_precise_lifetime)) ISIcon *another =
            [(ISIcon *)[NSClassFromString(@"ISIcon") alloc] initWithType:type];
        CHECK(!read_square([another CGImageForDescriptor:desc], fresh, side));

        unsigned initial = 0, opaque = 0, colored = 0, low = 255, high = 0, changed = 0;
        for (unsigned y = 12; y < side - 12; ++y) {
            for (unsigned x = 12; x < side - 12; ++x) {
                unsigned i = (y * side + x) * 4;
                initial += before[i + 3] >= 230;
                if (pixels[i + 3] < 230) continue;
                ++opaque;
                low = MIN(low, pixels[i + 1]);
                high = MAX(high, pixels[i + 1]);
                colored += abs(pixels[i] - pixels[i + 2]) > 40;
                changed += memcmp(first + i, pixels + i, 4) != 0;
            }
        }
        // A cold object can stay unchanged. Require real pixels on the new
        // lookup and agreement with a separate icon, even on a warm cache.
        if (output) [output appendBytes:pixels length:bytes];
        if (expected) CHECK(!memcmp(before, pixels, bytes));
        bool same = !memcmp(fresh, pixels, bytes);
        fprintf(stderr, "List %s: %s -> %s, %u -> %u opaque, retained %s, fresh %s, span %u, %u colored\n",
                name.UTF8String, object_getClassName(original), object_getClassName(reread), initial, opaque,
                memcmp(before, retained, bytes) ? "changed" : "unchanged", same ? "matches" : "differs",
                opaque ? high - low : 0, colored);
        valid &= same && opaque >= 2000 && high >= low + 40;
        if ([name isEqualToString:@"gear"]) memcpy(first, pixels, bytes);
        else valid &= colored > 256 && changed > 256;
    }
    CHECK(valid);
    return 0;
}

extern char **environ;

static int run_row_client(char *path, char *mode, char *file) {
    char *args[] = {path, "--auto-device", mode, file, NULL};
    pid_t child;
    CHECK(!posix_spawn(&child, path, NULL, NULL, args, environ));
    int status;
    CHECK(waitpid(child, &status, 0) == child && WIFEXITED(status));
    fprintf(stderr, "List client %d %s exit %d\n", child, mode, WEXITSTATUS(status));
    return WEXITSTATUS(status);
}

@protocol IconManager <NSObject>
+ (id<IconManager>)sharedInstance;
- (void)addObserver:(id)object;
- (void)removeObserver:(id)object;
@end

@interface VMIAIconObserver : NSObject
@property(atomic) NSUInteger calls;
@end
@implementation VMIAIconObserver
- (void)iconManager:(id)manager didInvalidateIcons:(id)icons {
    (void)manager;
    (void)icons;
    @synchronized (self) { self.calls++; }
}
@end

static int check_shared_rows(char *path, char *file) {
    ISImageDescriptor *desc = list_descriptor();
    CHECK(desc);
    Class<IconManager> cls = NSClassFromString(@"ISIconManager");
    CHECK([(Class)cls respondsToSelector:@selector(sharedInstance)]);
    id<IconManager> manager = [cls sharedInstance];
    CHECK([manager respondsToSelector:@selector(addObserver:)] &&
          [manager respondsToSelector:@selector(removeObserver:)]);
    VMIAIconObserver *observer = [VMIAIconObserver new];
    [manager addObserver:observer];
    ISIcon *icons[2];
    id<SymbolImage> originals[2];
    unsigned char before[2][row_bytes] = {0};
    for (unsigned i = 0; i < 2; ++i) {
        NSString *type = i ? @"com.apple.graphic-icon.accessibility" : @"com.apple.graphic-icon.gear";
        icons[i] = [(ISIcon *)[NSClassFromString(@"ISIcon") alloc] initWithType:type];
        CHECK([icons[i] respondsToSelector:@selector(imageForDescriptor:)]);
        originals[i] = [icons[i] imageForDescriptor:desc];
        CHECK([originals[i] respondsToSelector:@selector(CGImage)]);
        CHECK(!read_square([originals[i] CGImage], before[i], row_side));
    }
    CHECK(!run_row_client(path, "--write-rows", file));
    NSData *reference = [NSData dataWithContentsOfFile:[NSString stringWithUTF8String:file]];
    CHECK(reference.length == 2 * row_bytes);
    bool valid = true;
    for (unsigned pass = 0; pass < 2; ++pass) {
        if (pass) [[NSRunLoop currentRunLoop] runUntilDate:[NSDate dateWithTimeIntervalSinceNow:2]];
        for (unsigned i = 0; i < 2; ++i) {
            unsigned char held[row_bytes] = {0}, pixels[row_bytes] = {0};
            CHECK(!read_square([originals[i] CGImage], held, row_side));
            __attribute__((objc_precise_lifetime)) id<SymbolImage> image = [icons[i] imageForDescriptor:desc];
            CHECK([image respondsToSelector:@selector(CGImage)]);
            CHECK(!read_square([image CGImage], pixels, row_side));
            bool match = !memcmp(pixels, (const unsigned char *)reference.bytes + i * row_bytes, row_bytes);
            fprintf(stderr, "List %s +%us: %s retained %s, reread %s %s writer\n",
                    i ? "accessibility" : "gear", 2 * pass, object_getClassName(originals[i]),
                    memcmp(before[i], held, row_bytes) ? "changed" : "unchanged",
                    object_getClassName(image), match ? "matches" : "differs from");
            valid &= match;
        }
    }
    // A first insertion need not invalidate an existing cache entry.
    [manager removeObserver:observer];
    fprintf(stderr, "List invalidations observed: %lu\n", (unsigned long)observer.calls);
    CHECK(!run_row_client(path, "--read-rows", file));
    CHECK(valid);
    return 0;
}

// IconServices saves cache metadata with Foundation atomic writes. Check
// both a new path and a replacement in this test instance's temporary area.
static int check_cache_write(void) {
    NSString *tmp = NSProcessInfo.processInfo.environment[@"TMPDIR"];
    CHECK(tmp.length);
    NSURL *url = [NSURL fileURLWithPath:[tmp stringByAppendingPathComponent:NSUUID.UUID.UUIDString]];
    for (unsigned version = 1; version <= 2; ++version) {
        NSError *error = nil;
        NSData *data = [NSPropertyListSerialization dataWithPropertyList:@{@"version": @(version)}
                                                                  format:NSPropertyListBinaryFormat_v1_0
                                                                 options:0 error:&error];
        CHECK(data);
        BOOL ok = [data writeToURL:url options:NSDataWritingAtomic error:&error];
        if (!ok) fprintf(stderr, "Settings cache: %s\n", error.description.UTF8String);
        CHECK(ok && [data isEqualToData:[NSData dataWithContentsOfURL:url]]);
    }
    CHECK([[NSFileManager defaultManager] removeItemAtURL:url error:nil]);
    fprintf(stderr, "Settings cache: atomic creation and replacement passed\n");
    return 0;
}

// The 26.1 English Settings list uses seven symbol recipes and one named
// asset. Read their system definitions, including colors and rendering mode.
static int check_settings_rows(void) {
    NSString *version = NSProcessInfo.processInfo.environment[@"SIMULATOR_RUNTIME_VERSION"];
    if (![version isEqualToString:@"26.1"] && ![version hasPrefix:@"26.1."]) {
        fprintf(stderr, "SKIP Settings icon recipes: fixture targets iOS 26.1\n");
        return 0;
    }
    const char *root = getenv("SIMULATOR_ROOT");
    CHECK(root);
    NSString *bundle = [@(root) stringByAppendingPathComponent:@"System/Library/CoreServices/MobileCoreTypes.bundle"];
    NSDictionary *info = [NSDictionary dictionaryWithContentsOfFile:[bundle stringByAppendingPathComponent:@"Info.plist"]];
    CHECK(info);
    NSMutableDictionary *types = [NSMutableDictionary dictionary];
    for (NSString *key in @[@"UTImportedTypeDeclarations", @"UTExportedTypeDeclarations"]) {
        for (NSDictionary *entry in info[key]) {
            if (entry[@"UTTypeIdentifier"] && entry[@"UTTypeIcons"])
                types[entry[@"UTTypeIdentifier"]] = entry[@"UTTypeIcons"];
        }
    }
    Class<SymbolResource> symbols = NSClassFromString(@"ISGraphicSymbolResource");
    CHECK([(Class)symbols respondsToSelector:@selector(graphicSymbolResourceWithRecipe:url:)]);
    NSMutableSet *images = [NSMutableSet set];
    NSArray *rows = @[@"gear", @"accessibility", @"apple-intelligence", @"camera",
                      @"home-screen", @"search", @"standby", @"screen-time"];
    for (NSString *name in rows) @autoreleasepool {
        BOOL app = [name isEqualToString:@"apple-intelligence"];
        NSString *prefix = app ? @"com.apple.application-icon." : @"com.apple.graphic-icon.";
        NSDictionary *icons = types[[prefix stringByAppendingString:name]];
        fprintf(stderr, "Settings %s: ", name.UTF8String);
        CHECK(icons);
        id<SymbolResource> resource;
        if (app) {
            Class<SymbolResource> catalog = NSClassFromString(@"ISAssetCatalogResource");
            CHECK([(Class)catalog respondsToSelector:@selector(assetCatalogResourceWithURL:imageName:error:)]);
            NSURL *url = [NSURL fileURLWithPath:[bundle stringByAppendingPathComponent:@"Assets.car"]];
            CHECK(icons[@"UTTypeIconName"]);
            NSError *error = nil;
            resource = [catalog assetCatalogResourceWithURL:url imageName:icons[@"UTTypeIconName"] error:&error];
            if (!resource) fprintf(stderr, "%s\n", error.description.UTF8String);
        } else {
            CHECK(icons[@"ISGraphicIconConfiguration"]);
            resource = [symbols graphicSymbolResourceWithRecipe:icons[@"ISGraphicIconConfiguration"] url:nil];
        }
        CHECK(resource);
        unsigned char pixels[64 * 64 * 4] = {0};
        CHECK(!read_resource(resource, pixels));
        unsigned opaque = 0, low = 255, high = 0, chromatic = 0, edges = 0;
        // Ignore the rounded border. A solid placeholder can be fully opaque.
        for (unsigned y = 8; y < 56; ++y) {
            for (unsigned x = 8; x < 56; ++x) {
                const unsigned char *pixel = pixels + 4 * (y * 64 + x);
                if (pixel[3] < 230) continue;
                ++opaque;
                low = MIN(low, pixel[1]);
                high = MAX(high, pixel[1]);
                chromatic += abs(pixel[0] - pixel[2]) > 40;
                if (x > 8) {
                    const unsigned char *previous = pixel - 4;
                    if (previous[3] >= 230 && abs(pixel[1] - previous[1]) >= 5) ++edges;
                }
            }
        }
        fprintf(stderr, "%u opaque, green %u..%u, %u colored\n", opaque, low, high, chromatic);
        // A stacked icon can have a very light outline. Verify the outline
        // independently so an opaque vertical gradient alone cannot pass.
        CHECK(opaque >= 1024 && edges > 20);
        // The isolated client can see only the pale catalog outline. The
        // launchd client with the remote service must render the color layers.
        if (app && !VMIA_TEST_REMOTE_METAL) {
            if (high < low + 40)
                fprintf(stderr, "Settings %s: low contrast in catalog render\n", name.UTF8String);
        } else {
            CHECK(high >= low + 40);
            if (app || [name isEqualToString:@"accessibility"] || [name isEqualToString:@"screen-time"])
                CHECK(chromatic > 256);
        }
        [images addObject:[NSData dataWithBytes:pixels length:sizeof(pixels)]];
    }
    CHECK(images.count == rows.count);
    return 0;
}
#endif

// The Simulator SDK omits the duration variant from MTLCommandBuffer.
@protocol DurationBuffer
- (void)presentDrawable:(id<MTLDrawable>)drawable afterMinimumDuration:(CFTimeInterval)duration;
@end

@interface TestDrawable : NSObject <MTLDrawable>
@property(nonatomic, weak) id<MTLCommandBuffer> buffer;
@property(nonatomic) unsigned calls;
@property(nonatomic) SEL method;
@property(nonatomic) CFTimeInterval argument;
@property(nonatomic) MTLCommandBufferStatus status;
@end

@implementation TestDrawable
- (void)record:(SEL)method argument:(CFTimeInterval)value {
    self.calls++;
    self.method = method;
    self.argument = value;
    self.status = self.buffer.status;
}
- (void)present { [self record:_cmd argument:0]; }
- (void)presentAtTime:(CFTimeInterval)time { [self record:_cmd argument:time]; }
- (void)presentAfterMinimumDuration:(CFTimeInterval)duration { [self record:_cmd argument:duration]; }
@end

// Simulator notifications may be unavailable. Verify that the completion
// handler can see each new frame on the same shared surface without a sleep.
static int check_surface_completion(id<MTLDevice> device) {
    IOSurfaceRef surface = IOSurfaceCreate((__bridge CFDictionaryRef)@{
        @"IOSurfaceWidth": @64, @"IOSurfaceHeight": @64, @"IOSurfaceBytesPerElement": @4,
        @"IOSurfaceBytesPerRow": @256, @"IOSurfacePixelFormat": @(0x42475241)
    });
    CHECK(surface);
    MTLTextureDescriptor *desc = [MTLTextureDescriptor texture2DDescriptorWithPixelFormat:MTLPixelFormatBGRA8Unorm
                                                                                 width:64 height:64 mipmapped:NO];
    desc.storageMode = MTLStorageModeShared;
    desc.usage = MTLTextureUsageRenderTarget;
    id<MTLTexture> texture = [device newTextureWithDescriptor:desc iosurface:surface plane:0];
    id<MTLCommandQueue> queue = [device newCommandQueue];
    CHECK(texture && queue);
    for (unsigned frame = 0; frame < 3; ++frame) {
        MTLRenderPassDescriptor *pass = [MTLRenderPassDescriptor renderPassDescriptor];
        pass.colorAttachments[0].texture = texture;
        pass.colorAttachments[0].loadAction = MTLLoadActionClear;
        pass.colorAttachments[0].storeAction = MTLStoreActionStore;
        pass.colorAttachments[0].clearColor = MTLClearColorMake(frame == 0, frame == 1, frame == 2, 1);
        id<MTLCommandBuffer> buffer = [queue commandBuffer];
        id<MTLRenderCommandEncoder> encoder = [buffer renderCommandEncoderWithDescriptor:pass];
        CHECK(encoder);
        [encoder endEncoding];
        TestDrawable *drawable = [TestDrawable new];
        drawable.buffer = buffer;
        const SEL methods[] = {@selector(present), @selector(presentAtTime:), @selector(presentAfterMinimumDuration:)};
        const CFTimeInterval values[] = {0, 123.5, 0.125};
        if (frame == 0) [buffer presentDrawable:drawable];
        if (frame == 1) [buffer presentDrawable:drawable atTime:values[frame]];
        if (frame == 2) [(id<DurationBuffer>)buffer presentDrawable:drawable afterMinimumDuration:values[frame]];
        CHECK(drawable.calls == 0);
        uint32_t expected = 0xff000000u | (0xff0000u >> (8 * frame));
        dispatch_semaphore_t done = dispatch_semaphore_create(0);
        __block unsigned matched = 0;
        __block BOOL presented = NO;
        [buffer addCompletedHandler:^(id<MTLCommandBuffer> completed) {
            presented = drawable.calls == 1 && drawable.status == MTLCommandBufferStatusScheduled;
            if (completed.status == MTLCommandBufferStatusCompleted && !completed.error &&
                !IOSurfaceLock(surface, kIOSurfaceLockReadOnly, NULL)) {
                const uint8_t *base = IOSurfaceGetBaseAddress(surface);
                size_t stride = IOSurfaceGetBytesPerRow(surface);
                for (unsigned y = 0; base && y < 64; ++y) {
                    const uint32_t *row = (const uint32_t *)(base + y * stride);
                    for (unsigned x = 0; x < 64; ++x)
                        matched += row[x] == expected;
                }
                if (IOSurfaceUnlock(surface, kIOSurfaceLockReadOnly, NULL)) matched = 0;
            }
            dispatch_semaphore_signal(done);
        }];
        [buffer commit];
        CHECK(!dispatch_semaphore_wait(done, dispatch_time(DISPATCH_TIME_NOW, 10 * NSEC_PER_SEC)));
        CHECK(presented && drawable.calls == 1 && drawable.method == methods[frame]);
        CHECK(drawable.argument == values[frame]);
        fprintf(stderr, "IOSurface completion %u: %u/4096 pixels matched\n", frame + 1, matched);
        CHECK(matched == 4096);
    }
    CFRelease(surface);
    return 0;
}

#if VMIA_TEST_EARLY_METAL
// SpringBoard can ask Metal for a device from another class's +load.
// A driver relying solely on its own +load fails Metal's SPI check here.
static id<MTLDevice> earlyDevice;
@interface EarlyMetalClient : NSObject
@end
@implementation EarlyMetalClient
+ (void)load {
    @autoreleasepool {
        earlyDevice = MTLCreateSystemDefaultDevice();
    }
}
@end
#endif

int main(int argc, char **argv) {
    @autoreleasepool {
        const char *coreui = "/System/Library/PrivateFrameworks/CoreUI.framework/CoreUI";
        const char *icons = "/System/Library/PrivateFrameworks/IconServices.framework/IconServices";
#if VMIA_TEST_EARLY_METAL
        if (argc == 4 && (!strcmp(argv[2], "--write-rows") || !strcmp(argv[2], "--read-rows"))) {
            CHECK(dlopen(icons, RTLD_NOW));
            NSString *file = [NSString stringWithUTF8String:argv[3]];
            if (!strcmp(argv[2], "--read-rows")) {
                NSData *reference = [NSData dataWithContentsOfFile:file];
                CHECK(reference.length == 2 * row_bytes);
                return check_list_rows(nil, reference);
            }
            NSMutableData *output = [NSMutableData data];
            CHECK(!check_list_rows(output, nil));
            CHECK([output writeToFile:file atomically:NO]);
            return 0;
        }
        if ((argc == 6 && !strcmp(argv[2], "--cross-process-icons")) ||
            (argc == 5 && !strcmp(argv[2], "--async-icons"))) {
            if (!freopen(argv[3], "w", stderr)) return 1;
            setvbuf(stderr, NULL, _IONBF, 0);
            CHECK(dlopen(icons, RTLD_NOW));
            CHECK(settings_registered());
            if (argc == 5) return check_async_rows([NSString stringWithUTF8String:argv[4]]);
            return check_shared_rows(argv[4], argv[5]);
        }
        if (argc == 4 && (!strcmp(argv[2], "--icon-agent") || !strcmp(argv[2], "--registered-icons"))) {
            if (!freopen(argv[3], "w", stderr)) return 1;
            setvbuf(stderr, NULL, _IONBF, 0);
            CHECK(dlopen(icons, RTLD_NOW));
            if (!strcmp(argv[2], "--icon-agent")) return check_agent(false, false);
            CHECK(settings_registered());
            // Run the direct resource control last. Warming the renderer first
            // would change the cold request, and a good control cannot fix it.
            int agent = check_agent(true, false);
            int rows = check_list_rows(nil, nil);
            int prepared = check_agent(true, true);
            int resources = check_settings_rows();
            fprintf(stderr, "Settings checks: agent=%d prepared=%d resources=%d list=%d (0 means success)\n",
                    agent, prepared, resources, rows);
            return agent || prepared || resources || rows;
        }
#endif
        int icon_first = (argc == 3 || argc == 4) && !strcmp(argv[2], "--icon-first");
        CHECK(argc == 2 || icon_first);
        if (icon_first) {
            // Load both frameworks before requesting the shared context.
            if (argc == 4) {
                if (!freopen(argv[3], "w", stderr)) return 1;
                setvbuf(stderr, NULL, _IONBF, 0);
            }
            fprintf(stderr, "Loading CoreUI and IconServices\n");
            CHECK(dlopen(coreui, RTLD_NOW));
            CHECK(dlopen(icons, RTLD_NOW));
        }
#if VMIA_TEST_EARLY_METAL
        CHECK(!strcmp(argv[1], "--auto-device"));
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        if (!device || device != earlyDevice) {
            fprintf(stderr, "Metal early=%s main=%s same=%d driverLoaded=%d\n",
                    earlyDevice ? object_getClassName(earlyDevice) : "nil",
                    device ? object_getClassName(device) : "nil",
                    device == earlyDevice, NSClassFromString(@"VMIAMetalDevice") != Nil);
        }
        CHECK(earlyDevice);
        CHECK(device);
        CHECK(device == earlyDevice);
        CHECK(device.maxThreadsPerThreadgroup.width > 0);
        Protocol *spi = NSProtocolFromString(@"MTLDeviceSPI");
        CHECK(spi && [device conformsToProtocol:spi]);
        fprintf(stderr, "Metal discovered %s during +load with MTLDeviceSPI\n", class_getName([device class]));
#else
        void *driver = dlopen(argv[1], RTLD_NOW);
        if (!driver) fprintf(stderr, "%s\n", dlerror());
        CHECK(driver);
        int (*register_device)(void) = dlsym(driver, "vmia_sim_metal_register");
        CHECK(register_device && register_device());
        id<MTLDevice> device = MTLCreateSystemDefaultDevice();
        CHECK(register_device() && MTLCreateSystemDefaultDevice() == device);
#endif
        CHECK(device && [device isKindOfClass:NSClassFromString(@"VMIAMetalDevice")]);

        if (!icon_first) CHECK(dlopen(coreui, RTLD_NOW));
        if (icon_first) fprintf(stderr, "Requesting the first shared CoreUI context\n");
        Class<ShapeEffects> shape = NSClassFromString(@"CUIShapeEffectStack");
        CHECK(shape && [(Class)shape respondsToSelector:@selector(sharedCIContext)]);
        CIContext *context = [shape sharedCIContext];
        CHECK(context);
        if (icon_first) {
            fprintf(stderr, "Rendering icons before the color and UIKit checks\n");
            CHECK(!check_icons());
        }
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

        if (!icon_first) {
            CHECK(dlopen(icons, RTLD_NOW));
            CHECK(!check_icons());
        }
#if VMIA_TEST_EARLY_METAL
        CHECK(!check_cache_write());
        CHECK(!check_settings_rows());
#endif
        CHECK(!check_surface_completion(device));
        CHECK([shape sharedCIContext] == context && MTLCreateSystemDefaultDevice() == device);
        return 0;
    }
}
