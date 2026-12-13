// Declaration stubs of <CoreGraphics/CoreGraphics.h> (README.md): what the runtime uses, with the
// macOS SDK's prototypes and constant values.
#ifndef VMIA_STUB_COREGRAPHICS_H
#define VMIA_STUB_COREGRAPHICS_H

#include <CoreFoundation/CoreFoundation.h>
#include <stddef.h>

typedef double CGFloat;
typedef struct CGColorSpace *CGColorSpaceRef;
typedef struct CGDataProvider *CGDataProviderRef;
typedef struct CGImage *CGImageRef;

typedef uint32_t CGBitmapInfo;
enum { kCGBitmapByteOrder32Little = 2 << 12 };
typedef uint32_t CGImageAlphaInfo;
enum { kCGImageAlphaNoneSkipFirst = 6 };
typedef int32_t CGColorRenderingIntent;
enum { kCGRenderingIntentDefault = 0 };

typedef void (*CGDataProviderReleaseDataCallback)(void *info, const void *data, size_t size);

CGColorSpaceRef CGColorSpaceCreateDeviceRGB(void);
void CGColorSpaceRelease(CGColorSpaceRef space);
CGDataProviderRef CGDataProviderCreateWithData(void *info, const void *data, size_t size,
                                               CGDataProviderReleaseDataCallback releaseData);
void CGDataProviderRelease(CGDataProviderRef provider);
CGImageRef CGImageCreate(size_t width, size_t height, size_t bitsPerComponent, size_t bitsPerPixel,
                         size_t bytesPerRow, CGColorSpaceRef space, CGBitmapInfo bitmapInfo,
                         CGDataProviderRef provider, const CGFloat *decode, bool shouldInterpolate,
                         CGColorRenderingIntent intent);
void CGImageRelease(CGImageRef image);

#endif
